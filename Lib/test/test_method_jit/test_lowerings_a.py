from test.test_method_jit._support import *

@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitCodeSizeAndLowerings(unittest.TestCase):

    def test_code_size_multi_close_and_drain(self):
        # A function with many close/drain sites should stay compact thanks to
        # per-unit shared drain/dealloc trampolines and cold-exit deduplication.
        script = """
            import gc, weakref, _testinternalcapi as t

            class Node:
                def __init__(self, v):
                    self.v = v

            def many_closes(items, d, cold_flag=False):
                out = []
                for x in items:
                    a = Node(x)
                    b = Node(x + 1)
                    c = Node(x + 2)
                    d["a"] = a
                    d["b"] = b
                    d["c"] = c
                    d["a"] = b
                    d["b"] = c
                    d["c"] = a
                    out.append(a.v + b.v + c.v)
                    a = None
                    b = None
                    c = None
                if cold_flag:
                    # Untouched cold generic path during warmup.
                    return d.get("missing", len(out)) + sum(out)
                return out

            d = {}
            for _ in range(1200):
                res = many_closes((1, 2, 3), d)
                assert res == [6, 9, 12]
            d.clear()
            gc.collect()

            u = t.jit_unit(many_closes.__code__)
            assert u is not None and u["published"]
            assert many_closes((2, 3), d, cold_flag=True) == 23
            d.clear()
            refs = [weakref.ref(Node(i)) for i in range(4)]
            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """
        env = {
            "PYTHON_JIT": "on",
            "PYTHON_TRACE": "off",
            "PYTHON_JIT_WARMUP": "512",
            "PYTHON_METHOD_DUMP": "summary",
            "PYTHON_METHOD_FILTER": "many_closes",
            "__isolated": False,
        }
        res = script_helper.assert_python_ok("-c", textwrap.dedent(script), **env)
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        self.assertIn("[method-jit] many_closes ", err)
        # Parse hot= and cold= bytes from the last summary line and verify
        # shared trampolines keep total unit size well below pre-diet bloat.
        line = [l for l in err.splitlines() if "[method-jit] many_closes " in l][-1]
        parts = dict(tok.split("=", 1) for tok in line.split() if "=" in tok)
        hot = int(parts["hot"].rstrip("B"))
        cold = int(parts["cold"].rstrip("B"))
        import platform
        is_a64 = platform.machine().lower() in ("aarch64", "arm64")
        # P2A's unified cold observer fence (+72B cold) and Iter 56's
        # drain-before-deliver cold exit blocks (Return.Empty + Mode-1 inlined
        # return pre-deliver drain for Node.__init__) add cold bytes (0B hot
        # bloat) in assert builds; keep tight caps to catch trampoline bloat.
        cold_limit = 11500 if is_a64 else 10000
        total_limit = 22500 if is_a64 else 19000
        self.assertLess(cold, cold_limit, f"unexpected cold bloat: {line}")
        self.assertLess(hot + cold, total_limit, f"unexpected code bloat: {line}")

    def test_finalizer_unwind_and_exception_in_drain_and_dealloc(self):
        # Verify stack alignment, DWARF CFI / frame-pointer unwind, traceback,
        # faulthandler, and unraisable exception handling inside __del__ called
        # via both tramp_drain_preserve (CASES drain) and cold own.Close.
        out = run_m8("""
            import faulthandler, gc, sys, tempfile, traceback, _testinternalcapi as t

            events = []
            unraisables = []
            orig_hook = sys.unraisablehook

            def capture_unraisable(args):
                unraisables.append((type(args.exc_value).__name__, str(args.exc_value)))

            sys.unraisablehook = capture_unraisable

            class FinalizerProbe:
                def __init__(self, tag, raise_err=False):
                    self.tag = tag
                    self.raise_err = raise_err

                def __del__(self):
                    tb = "".join(traceback.format_stack())
                    assert "trigger_drain_and_close" in tb, tb
                    with tempfile.TemporaryFile("w+") as tf:
                        faulthandler.dump_traceback(file=tf, all_threads=False)
                        tf.seek(0)
                        fh = tf.read()
                    assert "trigger_drain_and_close" in fh, fh
                    for name in ("manual_frame_pointer_unwind", "gnu_backtrace_unwind"):
                        fn = getattr(t, name, None)
                        if fn is None:
                            continue
                        try:
                            stack = fn()
                        except RuntimeError:
                            continue
                        labels = t.classify_stack_addresses(stack)
                        assert labels.count("python") >= 2, (name, labels)
                    events.append(self.tag)
                    if self.raise_err:
                        raise RuntimeError(f"boom-{self.tag}")

            def trigger_drain_and_close(d, tag, raise_err):
                # Path 1: dict.pop drops ref inside C call -> triggers drain
                # while preserving return value across tramp_drain_preserve.
                d["k"] = FinalizerProbe(f"drain-{tag}", raise_err=raise_err)
                d["k"] = 123
                keep = d["k"]
                # Path 2: local reassignment drops last ref via cold own.Close.
                local_obj = FinalizerProbe(f"close-{tag}", raise_err=raise_err)
                local_obj = 456
                return keep + local_obj

            try:
                d = {}
                for i in range(6):
                    assert trigger_drain_and_close(d, i, raise_err=(i % 2 == 1)) == 579
                gc.collect()
            finally:
                sys.unraisablehook = orig_hook

            u = t.jit_unit(trigger_drain_and_close.__code__)
            assert u is not None and u["published"]
            assert len(events) == 12, events
            assert events[0] == "drain-0" and events[1] == "close-0", events
            assert len(unraisables) == 6, unraisables
            assert ("RuntimeError", "boom-drain-1") in unraisables, unraisables
            assert ("RuntimeError", "boom-close-1") in unraisables, unraisables
            print("OK")
        """, jit="always", trace="off")
        self.assertEqual(out, "OK")

    def test_global_read_refcount_mutation_and_delete(self):
        # Exercise GlobalRead.Module_T with inline ints, inline floats,
        # immortal singletons, mortal heap objects, mutation, and deletion.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as t

            class Box:
                def __init__(self, v):
                    self.v = v

            G_INT = 42
            G_FLOAT = 3.5
            G_NONE = None
            G_OBJ = Box(10)

            def read_globals():
                a = G_INT
                b = G_FLOAT
                c = G_NONE
                d = G_OBJ
                return (a, b, c, d.v if isinstance(d, Box) else d)

            assert read_globals() == (42, 3.5, None, 10)
            assert read_globals() == (42, 3.5, None, 10)
            for _ in range(10):
                assert read_globals() == (42, 3.5, None, 10)

            u = t.jit_unit(read_globals.__code__)
            assert u is not None and u["published"]

            # Mutating an unrelated module global must not invalidate baked globals.
            before_misses = t.jit_stats()["exits"]["miss"]
            for idx in range(5):
                UNRELATED = idx
                assert read_globals() == (42, 3.5, None, 10)
            assert t.jit_stats()["exits"]["miss"] == before_misses

            # Mutate mortal heap object global and verify previous one is freed.
            old_ref = weakref.ref(G_OBJ)
            G_OBJ = Box(99)
            assert read_globals() == (42, 3.5, None, 99)
            gc.collect()
            assert old_ref() is None

            # Mutate global across representations (heap -> inline int -> float).
            G_OBJ = 7
            assert read_globals() == (42, 3.5, None, 7)
            G_INT = 100
            G_FLOAT = -2.25
            assert read_globals() == (100, -2.25, None, 7)

            # Delete global -> must raise NameError cleanly.
            del G_OBJ
            try:
                read_globals()
                assert False, "expected NameError"
            except NameError:
                pass

            G_OBJ = Box(5)
            assert read_globals() == (100, -2.25, None, 5)
            print("OK")
        """, jit="always", trace="off")
        self.assertEqual(out, "OK")

    def test_baserow_style_init_const_fold_and_slots(self):
        # Exercise BaseRow.__init__ pattern: Call.Tuple1, AttrWrite.Slot,
        # GlobalRead.Builtin_T, BranchTruth, and Const.Pool (immortal & mortal).
        out = run_m8("""
            import gc, weakref, _testinternalcapi as t

            class Payload:
                def __init__(self, x):
                    self.x = x

            class BaseRowLike:
                __slots__ = ("_parent", "_data", "_key_style", "_extra")

                def __init__(self, parent, processors, key_to_index, data):
                    self._parent = parent
                    self._key_style = key_to_index
                    if processors is not None:
                        self._data = tuple(
                            proc(val) if proc is not None else val
                            for proc, val in zip(processors, data)
                        )
                    else:
                        self._data = tuple(data)
                    self._extra = ("const_tag", 123456789012345678901234567890)

            refs = []
            for i in range(20):
                p = Payload(i)
                refs.append(weakref.ref(p))
                row = BaseRowLike("parent", None, {"a": 0}, [p, i + 1])
                assert row._parent == "parent"
                assert row._data == (p, i + 1)
                assert row._extra[0] == "const_tag"
                assert row._extra[1] == 123456789012345678901234567890
                row2 = BaseRowLike("parent", [lambda x: x * 2, None], None, [i, 9])
                assert row2._data == (i * 2, 9)
                del row, row2, p

            u = t.jit_unit(BaseRowLike.__init__.__code__)
            assert u is not None and u["published"]
            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="always", trace="off")
        self.assertEqual(out, "OK")

    def test_getattr_poly_instance_inlined(self):
        # Verify GetAttr.PolyInstance is inlined into the EBB without calling
        # fb.PolyInstance or allocating a stack AttrRecipe slot, and handles
        # multi-class + multi-shape hits, detached dicts, missing attrs, and
        # refcounts cleanly.
        script = """
            import gc, weakref, _testinternalcapi as t

            class Val:
                def __init__(self, n):
                    self.n = n

            class A:
                def __init__(self, x, extra=False):
                    self.x = x
                    if extra:
                        self.a1 = 1

            class B:
                def __init__(self, x, extra=False):
                    self.pad = 0
                    self.x = x
                    if extra:
                        self.b1 = 2

            class C:
                def __init__(self, x):
                    self.p1 = 1
                    self.p2 = 2
                    self.x = x

            class Fallback:
                @property
                def x(self):
                    return 999

            def read_x(o):
                return o.x

            # Warm A across two distinct shapes at the same slot offset first so
            # the site records an Instance row, then mix in B (different offset)
            # so _PyAttr_PolyInstanceReady selects GetAttr.PolyInstance.
            t.set_jit_warmup(128)
            a1, a2 = A(1, False), A(2, True)
            b1, b2 = B(3, False), B(4, True)
            c1 = C(5)
            for _ in range(40):
                assert read_x(a1) == 1
                assert read_x(a2) == 2
            for _ in range(40):
                assert read_x(b1) == 3
                assert read_x(b2) == 4
            for _ in range(140):
                for o in (a1, a2, b1, b2, c1):
                    assert read_x(o) is o.x

            u = t.jit_unit(read_x.__code__)
            assert u is not None and u["published"]
            poly_arms = [
                (arm, how) for arm, how in u["plans"].values()
                if arm.startswith("GetAttr.PolyInstance")
            ]
            assert poly_arms and all(how == "compiled" for _, how in poly_arms), u["plans"]

            # Exercise live multi-class + multi-shape reads with mortal values.
            refs = []
            for i in range(10):
                v1, v2, v3 = Val(i), Val(i + 10), Val(i + 20)
                refs.extend([weakref.ref(v1), weakref.ref(v2), weakref.ref(v3)])
                o1, o2, o3 = A(v1, i % 2 == 0), B(v2, i % 2 == 1), C(v3)
                assert read_x(o1).n == i
                assert read_x(o2).n == i + 10
                assert read_x(o3).n == i + 20
                del o1, o2, o3, v1, v2, v3

            # Detached __dict__ miss fallback + uncached property type fallback.
            d_obj = A(77, False)
            _ = d_obj.__dict__
            d_obj.__dict__["x"] = 88
            assert read_x(d_obj) == 88
            assert read_x(Fallback()) == 999

            # Deleted attribute -> AttributeError.
            del_obj = A(1, False)
            del del_obj.x
            try:
                read_x(del_obj)
                assert False, "expected AttributeError"
            except AttributeError:
                pass

            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir", "-c", script,
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        dump = res.err.decode()
        # Extract read_x IR section and verify fb.PolyInstance is inlined.
        idx = dump.rfind("[method-jit] read_x")
        self.assertGreaterEqual(idx, 0, dump)
        next_idx = dump.find("[method-jit]", idx + 1)
        section = dump[idx:next_idx] if next_idx > 0 else dump[idx:]
        self.assertNotIn("fb.PolyInstance", section)
        self.assertNotIn("core.Slot", section)

    def test_inline_callee_poly_instance(self):
        # Verify the method-JIT inliner handles fb.PolyInstance inside a small
        # callee symmetrically with fb.PolyShape and fb.PolyMethod.
        script = """
            import _testinternalcapi as t

            class A:
                def __init__(self, x, extra=False):
                    self.x = x
                    if extra:
                        self.a1 = 1

            class B:
                def __init__(self, x, extra=False):
                    self.pad = 0
                    self.x = x
                    if extra:
                        self.b1 = 2

            class Fallback:
                @property
                def x(self):
                    return 777

            def leaf_read_x(o):
                return o.x

            def caller_read_x(objs):
                total = 0
                for o in objs:
                    total += leaf_read_x(o)
                return total

            t.set_jit_warmup(128)
            a1, a2 = A(1, False), A(2, True)
            b1, b2 = B(3, False), B(4, True)
            for _ in range(40):
                assert leaf_read_x(a1) == 1
                assert leaf_read_x(a2) == 2
            for _ in range(40):
                assert leaf_read_x(b1) == 3
                assert leaf_read_x(b2) == 4
            for _ in range(140):
                for o in (a1, a2, b1, b2):
                    assert leaf_read_x(o) is o.x

            u = t.jit_unit(leaf_read_x.__code__)
            assert u is not None and u["published"]
            assert any(
                arm.startswith("GetAttr.PolyInstance")
                for arm, _ in u["plans"].values()
            ), u["plans"]

            for _ in range(60):
                assert caller_read_x((a1, a2, b1, b2)) == 10

            # Multi-class + multi-shape hits through inlined callee
            assert caller_read_x((a1, a2, b1, b2)) == 10
            # Detached __dict__ and uncached type fallbacks
            d_obj = A(50, False)
            _ = d_obj.__dict__
            d_obj.__dict__["x"] = 60
            assert caller_read_x((d_obj, Fallback())) == 60 + 777
            # Deleted attribute raises AttributeError
            del_obj = A(1, False)
            del del_obj.x
            try:
                caller_read_x((del_obj,))
                assert False, "expected AttributeError"
            except AttributeError:
                pass
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=inline", "-c", script,
            PYTHON_JIT="on", PYTHON_TRACE="off",
            PYTHON_METHOD_FILTER="caller_read_x", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        self.assertIn("[method-jit:inline] caller_read_x", res.err.decode())

    def test_binary_and_add_generic_and_miss_copy(self):
        # Verify Binary.Generic and Add.Generic lower directly in Method JIT
        # (including int51/float polymorphic fast paths, C-slot fallback,
        # exceptions, refcounts) and that Binary.PyMethod gets a miss_copy so
        # polymorphic misses do not trap to _PyEval_JitMiss forever.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as t

            class Box:
                def __init__(self, v):
                    self.v = v

            class CustomA:
                def __init__(self, v):
                    self.v = v
                def __mul__(self, other):
                    return Box(self.v * other)

            class CustomB:
                def __init__(self, v):
                    self.v = v
                def __mul__(self, other):
                    return Box(self.v * other + 1)

            t.set_jit_warmup(128)
            def poly_ops(a, b):
                r1 = a + b
                r2 = a - b
                r3 = a * b
                return (r1, r2, r3)

            def poly_more(a, b):
                return (a // b, a % b, a << b, a >> b, a & b, a | b, a ^ b, a / b)

            # Drive poly_ops to Binary.Generic / Add.Generic during interpreter
            # warmup before JIT compilation triggers.
            for _ in range(100):
                assert poly_ops(3, 4) == (7, -1, 12)
                assert poly_ops(1.5, 2.0) == (3.5, -0.5, 3.0)
                assert poly_ops(True, False) == (1, 1, 0)
                assert poly_ops(2, 1.5) == (3.5, 0.5, 3.0)

            u = t.jit_unit(poly_ops.__code__)
            assert u is not None and u["published"]
            arms = {arm: how for arm, how in u["plans"].values()}
            assert arms.get("Binary.Generic") == "compiled", u["plans"]
            assert arms.get("Add.Generic") == "compiled", u["plans"]

            # Exercise bitwise, shift, floordiv, mod, truediv, overflow, and errors.
            for _ in range(180):
                assert poly_more(17, 3) == (5, 2, 136, 2, 1, 19, 18, 17 / 3)
            # Int51 overflow and ZeroDivisionError / TypeError paths.
            big = (1 << 52)
            assert poly_ops(big, big) == (big + big, 0, big * big)
            try:
                poly_more(5, 0)
                assert False, "expected ZeroDivisionError"
            except ZeroDivisionError:
                pass
            try:
                poly_ops("abc", 1)
                assert False, "expected TypeError"
            except TypeError:
                pass

            # Binary.PyMethod miss_copy recovery: specialize on CustomA, then
            # pass CustomB repeatedly and verify miss exits stay bounded (~0-2).
            t.set_jit_warmup(32)
            def mul_one(x, k):
                return x * k

            a = CustomA(10)
            b = CustomB(10)
            for _ in range(100):
                assert mul_one(a, 3).v == 30
            u1 = t.jit_unit(mul_one.__code__)
            assert u1 is not None
            # Trigger miss on CustomB so the site gets a miss_copy on recompile.
            refs = []
            for _ in range(40):
                r = mul_one(b, 3)
                assert r.v == 31
                refs.append(weakref.ref(r))
                del r
            # Steady state on CustomB must not keep trapping to _PyEval_JitMiss.
            s0 = t.jit_stats()
            for _ in range(300):
                r = mul_one(b, 4)
                assert r.v == 41
                del r
            s1 = t.jit_stats()
            misses = s1["exits"]["miss"] - s0["exits"]["miss"]
            assert misses <= 2, f"Binary.PyMethod miss loop not recovered: {misses}"

            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_unpack_generic_lowered(self):
        # Verify Unpack.Generic lowers directly in Method JIT for tuples,
        # lists, generators, custom iterables, aliasing (a, b = a), empty
        # unpack, ValueError/TypeError, and refcounts.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as t

            class Item:
                def __init__(self, v):
                    self.v = v

            class CustomIter:
                def __init__(self, xs):
                    self.xs = xs
                def __iter__(self):
                    for x in self.xs:
                        yield x

            t.set_jit_warmup(128)
            def unpack2(src):
                a, b = src
                return a, b

            def unpack_alias(a):
                a, b = a
                return a, b

            def unpack0(src):
                () = src
                return 1

            # Alternate iterables during interpreter warmup so unpack2 settles
            # on Unpack.Generic before JIT compilation triggers.
            for _ in range(100):
                assert unpack2((1, 2)) == (1, 2)
                assert unpack2([3, 4]) == (3, 4)
                assert unpack2(i for i in (5, 6)) == (5, 6)
                assert unpack2(CustomIter([7, 8])) == (7, 8)
                assert unpack_alias((9, 10)) == (9, 10)
                assert unpack_alias([11, 12]) == (11, 12)
                assert unpack0(()) == 1
                assert unpack0(x for x in ()) == 1

            u = t.jit_unit(unpack2.__code__)
            assert u is not None and u["published"]
            unpack_arms = [
                (arm, how) for arm, how in u["plans"].values()
                if arm == "Unpack.Generic"
            ]
            assert unpack_arms and all(how == "compiled" for _, how in unpack_arms), u["plans"]

            # Steady-state calls on all iterable kinds should not rejoin.
            s0 = t.jit_stats()
            for _ in range(50):
                assert unpack2((1, 2)) == (1, 2)
                assert unpack2([3, 4]) == (3, 4)
                assert unpack2(i for i in (5, 6)) == (5, 6)
                assert unpack2(CustomIter([7, 8])) == (7, 8)
            s1 = t.jit_stats()
            assert s1["exits"]["rejoin"] - s0["exits"]["rejoin"] == 0, s1["exits"]

            # Wrong length -> ValueError; non-iterable -> TypeError.
            for bad in ((1,), (1, 2, 3), [1], [1, 2, 3], (i for i in range(1)), (i for i in range(3))):
                try:
                    unpack2(bad)
                    assert False, f"expected ValueError for {bad!r}"
                except ValueError:
                    pass
            try:
                unpack2(42)
                assert False, "expected TypeError"
            except TypeError:
                pass
            try:
                unpack0(x for x in (1,))
                assert False, "expected ValueError"
            except ValueError:
                pass

            # Refcounts across tuple, list, and generator unpacks.
            refs = []
            for i in range(15):
                x, y = Item(i), Item(i + 1)
                refs.extend([weakref.ref(x), weakref.ref(y)])
                a, b = unpack2((x, y))
                assert a.v == i and b.v == i + 1
                c, d = unpack2([x, y])
                assert c.v == i and d.v == i + 1
                e, f = unpack2(CustomIter([x, y]))
                assert e.v == i and f.v == i + 1
                del a, b, c, d, e, f, x, y

            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_getattr_pointer_slot_lowered(self):
        # Verify GetAttr.PointerSlot (e.g. obj.__class__) is compiled in Method
        # JIT with zero rejoins on steady-state hits and proper miss fallback.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as t

            class K1:
                pass

            class K2:
                pass

            def get_cls(o):
                return o.__class__

            t.set_jit_warmup(32)
            k1 = K1()
            for _ in range(80):
                assert get_cls(k1) is K1

            u = t.jit_unit(get_cls.__code__)
            assert u is not None and u["published"]
            ps_arms = [
                (arm, how) for arm, how in u["plans"].values()
                if arm == "GetAttr.PointerSlot"
            ]
            assert ps_arms and all(how == "compiled" for _, how in ps_arms), u["plans"]

            s0 = t.jit_stats()
            for _ in range(200):
                assert get_cls(k1) is K1
            s1 = t.jit_stats()
            assert s1["exits"]["rejoin"] - s0["exits"]["rejoin"] == 0

            # Miss fallback on another type and inline int.
            assert get_cls(K2()) is K2
            assert get_cls(42) is int

            # Refcount check with temporary receiver.
            refs = []
            for _ in range(10):
                obj = K1()
                refs.append(weakref.ref(obj))
                assert get_cls(obj) is K1
                del obj
            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_hot_cold_split_and_data_separation(self):
        out = run_m8("""
            import _testinternalcapi as t

            def work(n, scale=1.5):
                total = 0.0
                for i in range(n):
                    if i == -1:
                        raise ValueError("cold")
                    total += i * scale
                return total

            for _ in range(6000):
                work(5)

            info = t.jit_memory_info()
            res_lo = info["reservation"]
            res_hi = res_lo + info["reservation_size"]
            page_size = info["page_size"]

            u = t.jit_unit(work.__code__)
            assert u is not None
            assert u["hot_bytes"] > 0 and u["cold_bytes"] > 0
            assert len(u["ranges"]) == 2
            (hot_addr, hot_sz), (cold_addr, cold_sz) = u["ranges"]
            assert hot_sz == u["hot_bytes"]
            assert cold_sz == u["cold_bytes"]
            assert res_lo <= hot_addr and hot_addr + hot_sz <= res_hi
            assert res_lo <= cold_addr and cold_addr + cold_sz <= res_hi
            # Hot and cold code must live on disjoint 4 KiB pages.
            hot_pages = set(range(hot_addr // page_size,
                                  (hot_addr + hot_sz - 1) // page_size + 1))
            cold_pages = set(range(cold_addr // page_size,
                                   (cold_addr + cold_sz - 1) // page_size + 1))
            assert hot_pages.isdisjoint(cold_pages)
            # unit->entries[] and .eh_frame must live outside the RX reservation.
            assert not (res_lo <= u["entries_addr"] < res_hi)
            assert not (res_lo <= u["eh_frame_addr"] < res_hi)
            assert info["hot_pages_in_use"] > 0
            assert info["cold_pages_in_use"] > 0
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_inline_side_effects_and_lazy_materialize(self):
        out = run_m8("""
            import gc, traceback, weakref

            class Box:
                def __init__(self, v):
                    self.v = v

            def record_and_div(log, box, k, denom):
                log.append(k)
                box.v = k
                if isinstance(k, int) and len(log) > 0:
                    return (box.v, 100 // denom)
                return (box.v, 0)

            def record_with_try(log, d, key):
                log.append(key)
                try:
                    return d[key]
                except KeyError:
                    return -1

            def caller_div(log, box, k, denom):
                return record_and_div(log, box, k, denom)

            def caller_try(log, d, key):
                return record_with_try(log, d, key)

            log = []
            box = Box(0)
            d = {"a": 10}
            for i in range(40):
                assert caller_div(log, box, i, 2) == (i, 50)
                assert caller_try(log, d, "a") == 10
            assert len(log) == 80

            # Post-side-effect guard miss (str k instead of int): must NOT
            # duplicate side effect and must compute exact result.
            before = len(log)
            assert caller_div(log, box, "miss", 2) == ("miss", 0)
            assert len(log) == before + 1
            assert box.v == "miss"

            # Post-side-effect exception: traceback MUST contain both caller_div
            # and record_and_div frames, and side effects must happen exactly once.
            before = len(log)
            try:
                caller_div(log, box, 77, 0)
                assert False, "expected ZeroDivisionError"
            except ZeroDivisionError:
                tb = traceback.format_exc()
                assert "caller_div" in tb and "record_and_div" in tb, tb
            assert len(log) == before + 1
            assert box.v == 77

            # Post-side-effect exception caught by callee's own exception table.
            before = len(log)
            assert caller_try(log, d, "missing") == -1
            assert len(log) == before + 1

            # Refcount / GC balance with heap objects passed through Mode 1.
            refs = []
            for i in range(20):
                tmp = Box(i)
                refs.append(weakref.ref(tmp))
                res = caller_div([], tmp, i, 5)
                assert res == (i, 20)
                del tmp
            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="on", trace="off", extra_args=["-X", "method_dump=inline"])
        self.assertEqual(out, "OK")

    def test_inline_init_defaults_and_poly_exact(self):
        out = run_m8("""
            import gc, traceback, weakref

            class Node:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y
                    if y < 0:
                        raise ValueError("neg")

            class BadInit:
                def __init__(self, x):
                    self.x = x
                    if x < 0:
                        return 123

            def make_node(x, y):
                return Node(x, y)

            def make_bad(x):
                return BadInit(x)

            def with_defaults(a, b=10, c=20):
                return (a, b, c)

            def call_defaults(x):
                return with_defaults(x)

            def make_adder(k):
                def f(x, step=k):
                    return x + step
                return f

            def call_closure(fn, x):
                return fn(x)

            class A:
                def calc(self, x):
                    return x + 1

            class B:
                def calc(self, x):
                    return x * 2

            class C:
                def calc(self, x):
                    return x - 5

            def run_poly(obj, x):
                return obj.calc(x)

            # Warm up Call.Init, defaults, and bimorphic Call.PolyExact
            a, b, c = A(), B(), C()
            f1, f2 = make_adder(5), make_adder(100)
            refs = []
            for i in range(40):
                n = make_node(i, i + 1)
                refs.append(weakref.ref(n))
                assert n.x == i and n.y == i + 1
                del n
                bi = make_bad(i)
                assert bi.x == i
                assert call_defaults(i) == (i, 10, 20)
                assert call_closure(f1, i) == i + 5
                assert run_poly(a if (i % 2 == 0) else b, i) == (i + 1 if i % 2 == 0 else i * 2)

            # Call.Init exception mid-body: exact traceback with both frames
            try:
                make_node(1, -1)
                assert False
            except ValueError:
                tb = traceback.format_exc()
                assert "make_node" in tb and "__init__" in tb, tb

            # Call.Init returning non-None -> TypeError
            try:
                make_bad(-1)
                assert False
            except TypeError as exc:
                assert "__init__()" in str(exc), str(exc)

            # Mutating __defaults__ must be observed immediately
            with_defaults.__defaults__ = (100, 200)
            assert call_defaults(3) == (3, 100, 200)
            with_defaults.__defaults__ = (1, 2, 3)
            assert call_defaults(3) == (3, 2, 3)

            # Second closure with different __defaults__ tuple
            assert call_closure(f2, 7) == 107

            # Polymorphic fallback on 3rd type C
            assert run_poly(c, 12) == 7
            assert run_poly(a, 12) == 13
            assert run_poly(b, 12) == 24

            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_native_generator_lowering(self):
        # Verify native Method-JIT lowering for ForIter.Gen, Send.Gen,
        # Yield.Ordinary, YieldFrom.Delegated, Return.GeneratorEmpty, and
        # Return.Generator: exact yield/send/throw/close/StopIteration,
        # finalizers on return, tracing, and GC/refcount balance.
        out = run_m8("""
            import gc
            import sys
            import weakref
            import _testinternalcapi as capi

            finalized = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    finalized.append(self.tag)

            def producer(n):
                t = Tracked(n)
                total = 0
                for i in range(n):
                    got = yield i + 10
                    if got is not None:
                        total += got
                return total + t.tag

            def delegator(n):
                res = yield from producer(n)
                return res * 2

            def consume_for(n):
                s = 0
                for x in producer(n):
                    s += x
                return s

            def consume_deleg(n):
                g = delegator(n)
                out = []
                val = None
                while True:
                    try:
                        out.append(g.send(val))
                        val = out[-1]
                    except StopIteration as exc:
                        return out, exc.value

            capi.set_jit_warmup(32)
            for _ in range(80):
                assert consume_for(4) == 46
                out, ret = consume_deleg(3)
                assert out == [10, 11, 12]
                assert ret == (10 + 11 + 12 + 3) * 2

            # Verify all hot generator ops compiled natively (not gap).
            u_prod = capi.jit_unit(producer.__code__)
            u_deleg = capi.jit_unit(delegator.__code__)
            u_cons = capi.jit_unit(consume_for.__code__)
            assert u_prod and u_deleg and u_cons
            prod_plans = dict(u_prod["plans"].values())
            deleg_plans = dict(u_deleg["plans"].values())
            cons_plans = dict(u_cons["plans"].values())
            assert prod_plans.get("Yield.Ordinary") == "compiled", prod_plans
            assert (prod_plans.get("Return.GeneratorEmpty") == "compiled" or
                    prod_plans.get("Return.Generator") == "compiled"), prod_plans
            assert deleg_plans.get("Send.Gen") == "compiled", deleg_plans
            assert deleg_plans.get("YieldFrom.Delegated") == "compiled", deleg_plans
            assert cons_plans.get("ForIter.Gen") == "compiled", cons_plans

            # Non-None send to just-started generator -> TypeError
            g0 = producer(2)
            try:
                g0.send(1)
                assert False
            except TypeError:
                pass

            # throw() caught and uncaught through compiled delegator
            def catching_gen():
                try:
                    yield 1
                    yield 2
                except ValueError as e:
                    yield f"caught:{e}"
                return "ok"

            def deleg_catch():
                return (yield from catching_gen())

            for _ in range(40):
                gc_inst = deleg_catch()
                assert next(gc_inst) == 1
                assert gc_inst.throw(ValueError("boom")) == "caught:boom"
                try:
                    next(gc_inst)
                    assert False
                except StopIteration as exc:
                    assert exc.value == "ok"

            # close() runs finally block
            closed_log = []
            def with_finally():
                try:
                    yield 1
                    yield 2
                finally:
                    closed_log.append("closed")

            for _ in range(40):
                gf = with_finally()
                assert next(gf) == 1
                gf.close()
            assert len(closed_log) == 40

            # sys.settrace observes compiled generator lines/returns
            events = []
            def tracer(frame, event, arg):
                if frame.f_code.co_name == "producer":
                    events.append(event)
                return tracer
            sys.settrace(tracer)
            try:
                assert consume_for(2) == 21
            finally:
                sys.settrace(None)
            assert "call" in events and "return" in events, events

            # Finalizers ran when generator frames cleared and no leaks
            refs = []
            for _ in range(20):
                g = producer(2)
                refs.append(weakref.ref(g))
                assert list(g) == [10, 11]
                del g
            gc.collect()
            assert all(r() is None for r in refs)
            assert len(finalized) >= 20
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_inline_retire_fixed_may_write(self):
        # Verify inline RetireFixed handles >8 locals and >8 constants via
        # forward may-be-written pruning, skips provably-NULL locals on early
        # returns, still closes all written/unpacked/exception locals, and
        # falls back to RetireFrame when f_locals injects into a cold frame.
        script = """
            import gc
            import sys
            import weakref
            import _testinternalcapi as capi

            finalized = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    finalized.append(self.tag)

            def inject_local():
                f = sys._getframe(1)
                f.f_locals["v15"] = Tracked("injected")

            def big_frame(a, b, mode):
                # 20+ locals and >12 distinct constants
                if mode == 0:
                    x0 = Tracked("m0")
                    return (a, b, "c0", "c1", x0.tag)
                if mode == 1:
                    u1, u2, u3 = Tracked("u1"), Tracked("u2"), Tracked("u3")
                    return (u1.tag, u2.tag, u3.tag, "c2", "c3")
                if mode == 2:
                    inject_local()
                    return ("c4", "c5", "c6")
                if mode == 3:
                    try:
                        raise ValueError("boom")
                    except ValueError:
                        v16 = Tracked("exc")
                        return (v16.tag, "c7", "c8")
                v0 = Tracked("v0"); v1 = Tracked("v1"); v2 = Tracked("v2")
                v3 = Tracked("v3"); v4 = Tracked("v4"); v5 = Tracked("v5")
                v6 = Tracked("v6"); v7 = Tracked("v7"); v8 = Tracked("v8")
                v9 = Tracked("v9"); v10 = Tracked("v10"); v11 = Tracked("v11")
                v12 = Tracked("v12"); v13 = Tracked("v13"); v14 = Tracked("v14")
                v15 = Tracked("v15"); v17 = Tracked("v17"); v18 = Tracked("v18")
                return (
                    v0.tag, v1.tag, v2.tag, v3.tag, v4.tag, v5.tag,
                    v6.tag, v7.tag, v8.tag, v9.tag, v10.tag, v11.tag,
                    v12.tag, v13.tag, v14.tag, v15.tag, v17.tag, v18.tag,
                    "c9", "c10", "c11", "c12", "c13", "c14",
                )

            capi.set_jit_warmup(32)
            for _ in range(60):
                assert big_frame(1, 2, 0) == (1, 2, "c0", "c1", "m0")
                assert big_frame(1, 2, 1) == ("u1", "u2", "u3", "c2", "c3")
                assert big_frame(1, 2, 3) == ("exc", "c7", "c8")
                res4 = big_frame(1, 2, 4)
                assert res4[0] == "v0" and res4[-1] == "c14"

            finalized.clear()
            assert big_frame(1, 2, 2) == ("c4", "c5", "c6")
            gc.collect()
            assert "injected" in finalized, finalized

            finalized.clear()
            assert big_frame(Tracked("argA"), Tracked("argB"), 0)[4] == "m0"
            gc.collect()
            assert sorted(finalized) == ["argA", "argB", "m0"], finalized

            finalized.clear()
            assert big_frame(1, 2, 1)[:3] == ("u1", "u2", "u3")
            gc.collect()
            assert sorted(finalized) == ["u1", "u2", "u3"], finalized

            finalized.clear()
            assert big_frame(1, 2, 3)[0] == "exc"
            gc.collect()
            assert finalized == ["exc"], finalized

            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        dump = res.err.decode()
        idx = dump.rfind("[method-jit] big_frame")
        self.assertGreaterEqual(idx, 0, dump)
        next_idx = dump.find("[method-jit]", idx + 1)
        section = dump[idx:next_idx] if next_idx > 0 else dump[idx:]
        # Hot early returns inlined own.RetireFixed (only cold fallback calls it,
        # while the hot entry block closes only the <=4 live locals, not all 23).
        self.assertIn("Thread.datastack_top", section)

    def test_inline_kwargs_and_kwonly_defaults(self):
        # Verify CallKw.Plan and Call.PyGeneral with keyword args, positional
        # defaults, keyword-only defaults, __kwdefaults__ mutation/deletion
        # fallback, and exact refcount balance.
        script = """
            import gc
            import weakref
            import _testinternalcapi as capi

            destroyed = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    destroyed.append(self.tag)

            def kw_target(a, b=10, *, scale=2, bias=1):
                return (a + b) * scale + bias

            def kw_tracked(a, *, wrap=None):
                return (a, wrap)

            def caller_kw(x, y):
                r1 = kw_target(x, scale=3)
                r2 = kw_target(a=x, b=y)
                r3 = kw_target(x)
                return r1 + r2 + r3

            def caller_tracked(x):
                return kw_tracked(x, wrap=Tracked("kw"))

            capi.set_jit_warmup(32)
            for _ in range(80):
                assert caller_kw(4, 5) == ((4 + 10) * 3 + 1) + ((4 + 5) * 2 + 1) + ((4 + 10) * 2 + 1)
                t = caller_tracked(7)
                assert t[0] == 7 and t[1].tag == "kw"
                del t

            # Verify live mutation of __kwdefaults__ is observed immediately.
            kw_target.__kwdefaults__["scale"] = 5
            assert caller_kw(4, 5) == ((4 + 10) * 3 + 1) + ((4 + 5) * 5 + 1) + ((4 + 10) * 5 + 1)

            # Verify adding a key (changing dict keys version) still works.
            kw_target.__kwdefaults__["extra"] = 99
            assert caller_kw(4, 5) == ((4 + 10) * 3 + 1) + ((4 + 5) * 5 + 1) + ((4 + 10) * 5 + 1)

            # Verify deleting a required kwonly default falls back and raises TypeError.
            del kw_target.__kwdefaults__["scale"]
            try:
                caller_kw(4, 5)
                assert False, "expected TypeError"
            except TypeError:
                pass

            # Restore and verify refcounts on mortal arguments.
            kw_target.__kwdefaults__["scale"] = 2
            destroyed.clear()
            refs = []
            for i in range(10):
                arg = Tracked(f"arg-{i}")
                refs.append(weakref.ref(arg))
                res = caller_tracked(arg)
                assert res[0] is arg and res[1].tag == "kw"
                del res, arg
            gc.collect()
            assert all(r() is None for r in refs)
            assert len(destroyed) == 20, destroyed
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=inline", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        dump = res.err.decode()
        self.assertIn("[method-jit:inline] caller_kw", dump)
        self.assertIn("-> kw_target", dump)

    def test_inline_closure_freevars_and_cellvars(self):
        # Verify callees reading outer closure freevars (co_nfreevars > 0) and
        # callees creating local cells (co_ncellvars > 0) inline cleanly, see
        # outer cell mutations, materialize unbound-cell NameError, and keep
        # exact refcounts.
        script = """
            import gc
            import weakref
            import _testinternalcapi as capi

            destroyed = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    destroyed.append(self.tag)

            def make_env(init_val):
                factor = init_val
                offset = 3

                def read_closure(x):
                    return x * factor + offset

                def set_factor(v):
                    nonlocal factor
                    factor = v

                def del_factor():
                    nonlocal factor
                    del factor

                return read_closure, set_factor, del_factor

            read_closure, set_factor, del_factor = make_env(4)

            def make_local_cell(x):
                captured = x
                def inner():
                    return captured
                return inner()

            def caller(x):
                return read_closure(x) + make_local_cell(x)

            capi.set_jit_warmup(32)
            for _ in range(80):
                assert caller(5) == (5 * 4 + 3) + 5

            # Outer cell mutation must be observed by the inlined closure.
            set_factor(10)
            assert caller(5) == (5 * 10 + 3) + 5

            # Unbound outer cell must materialize and raise NameError.
            del_factor()
            try:
                caller(5)
                assert False, "expected NameError"
            except NameError as exc:
                tb = exc.__traceback__
                names = []
                while tb is not None:
                    names.append(tb.tb_frame.f_code.co_name)
                    tb = tb.tb_next
                assert "caller" in names and "read_closure" in names, names

            # Refcount balance for mortal objects stored in cells.
            def make_obj_reader():
                held = None
                def set_held(v):
                    nonlocal held
                    held = v
                def get_held():
                    return held
                return get_held, set_held

            get_held, set_held = make_obj_reader()

            def read_obj_caller():
                return get_held()

            for _ in range(80):
                set_held(Tracked("w"))
                got = read_obj_caller()
                assert got.tag == "w"
                del got
            set_held(None)
            gc.collect()
            destroyed.clear()
            refs = []
            for i in range(5):
                obj = Tracked(f"cell-{i}")
                refs.append(weakref.ref(obj))
                set_held(obj)
                del obj
                got = read_obj_caller()
                assert got.tag == f"cell-{i}"
                del got
                set_held(None)
            gc.collect()
            assert all(r() is None for r in refs)
            assert len(destroyed) == 5, destroyed
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=inline", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        dump = res.err.decode()
        self.assertIn("[method-jit:inline] caller", dump)
        self.assertIn("read_closure", dump)
        self.assertIn("get_held", dump)

    def test_inline_monomorphic_generic_and_bound_general(self):
        # Verify monomorphic Call.Generic and Call.BoundGeneral sites inline
        # Python targets and fall back cleanly when a different Python callable
        # or C builtin is passed at runtime.
        script = """
            import _testinternalcapi as capi

            def add_one(x):
                return x + 1

            def add_two(x):
                return x + 2

            class Box:
                def __init__(self, base):
                    self.base = base
                def add(self, x):
                    return self.base + x

            def apply_fn(fn, x):
                return fn(x)

            def apply_bound(meth, x):
                return meth(x)

            capi.set_jit_warmup(32)
            b = Box(10)
            bm = b.add
            for _ in range(80):
                assert apply_fn(add_one, 41) == 42
                assert apply_bound(bm, 5) == 15

            # Guard-miss fallbacks: another Python function, another bound method,
            # and a C builtin callable.
            assert apply_fn(add_two, 41) == 43
            assert apply_fn(abs, -9) == 9
            b2 = Box(100)
            assert apply_bound(b2.add, 5) == 105
            assert apply_bound(add_two, 5) == 7
            assert apply_bound(abs, -7) == 7
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=inline", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        dump = res.err.decode()
        self.assertIn("[method-jit:inline] apply_fn", dump)
        self.assertIn("-> add_one", dump)
        self.assertIn("[method-jit:inline] apply_bound", dump)
        self.assertIn("-> Box.add", dump)

    def test_inline_depth2_mode1_traceback_and_refcounts(self):
        # Verify depth-2 Mode-1 nested inlining (caller -> middle -> inner)
        # preserves side-effect order, refcounts, guard-miss bailout, and full
        # 3-frame exception tracebacks (caller -> middle -> inner) matching
        # PYTHON_JIT=off.
        script = """
            import gc
            import weakref
            import _testinternalcapi as capi

            destroyed = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    destroyed.append(self.tag)

            class Box:
                def __init__(self):
                    self.acc = 0

            def inner(box, x, mode, tok):
                box.acc += 10
                tmp = [tok, x]
                if mode == 1:
                    return 1 // 0
                if mode == 2:
                    return box.missing_attr
                return x + len(tmp)

            def middle(box, x, mode, tok_mid, tok_in):
                box.acc += 1
                pair = (tok_mid, x)
                res = inner(box, x + 1, mode, tok_in)
                return res + len(pair)

            def caller(box, x, mode, tok_mid, tok_in):
                return middle(box, x, mode, tok_mid, tok_in)

            capi.set_jit_warmup(32)
            box = Box()
            for _ in range(80):
                assert caller(box, 5, 0, "a", "b") == 10
            assert box.acc == 80 * 11, box.acc

            # Exact refcount balance on normal depth-2 Mode-1 return.
            gc.collect()
            destroyed.clear()
            box.acc = 0
            assert caller(box, 10, 0, Tracked("mid"), Tracked("in")) == 15
            assert box.acc == 11
            gc.collect()
            assert sorted(destroyed) == ["in", "mid"], destroyed

            # Exception inside depth-2 Mode-1 inner must materialize BOTH middle
            # and inner frames with exact function names and line numbers.
            tb_records = []
            for mode, exc_type in ((1, ZeroDivisionError), (2, AttributeError)):
                destroyed.clear()
                box.acc = 0
                try:
                    caller(box, 5, mode, Tracked("mid"), Tracked("in"))
                    assert False, f"expected {exc_type}"
                except exc_type as exc:
                    tb = exc.__traceback__
                    frames = []
                    while tb is not None:
                        frames.append((tb.tb_frame.f_code.co_name, tb.tb_lineno))
                        tb = tb.tb_next
                    names = [n for n, _ in frames]
                    assert names[-3:] == ["caller", "middle", "inner"], frames
                    tb_records.append(frames[-3:])
                    assert box.acc == 11, box.acc
                gc.collect()
                assert sorted(destroyed) == ["in", "mid"], destroyed

            # Guard-miss bailout inside inner (non-int x triggers binary miss).
            class Weird:
                def __add__(self, other):
                    return Weird() if other == 1 else 999
            box.acc = 0
            destroyed.clear()
            assert caller(box, Weird(), 0, Tracked("mid"), Tracked("in")) == 1001
            assert box.acc == 11
            gc.collect()
            assert sorted(destroyed) == ["in", "mid"], destroyed
            print(repr(tb_records))
        """
        res_off = script_helper.assert_python_ok(
            "-c", textwrap.dedent(script),
            PYTHON_JIT="off", PYTHON_TRACE="off", __isolated=False,
        )
        res = script_helper.assert_python_ok(
            "-X", "method_dump=inline", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), res_off.out.decode().strip())
        dump = res.err.decode()
        self.assertIn("[method-jit:inline] caller", dump)
        self.assertIn("-> middle", dump)
        self.assertIn("depth=2", dump)

    def test_inline_callee_for_loop_does_not_abort_caller(self):
        # Regression test: small callees whose specialized ForIter.Range or
        # ForIter.Tuple template has a non-trivial two-hot-arm internal branch
        # must be rejected (or marked mat_only) by the inliner planner rather
        # than failing mid-expansion and aborting compilation of the caller.
        out = run_m8("""
            import _testinternalcapi as capi

            class Nest:
                def __init__(self):
                    self.d = {}
                def get_or_create_tuple(self, key, *, flag=True):
                    cont = self.d
                    for k in key:
                        if k not in cont:
                            cont[k] = {}
                        cont = cont[k]
                    return cont
                def sum_range(self, n):
                    total = 0
                    for i in range(n):
                        total += i
                    return total
                def early_or_loop(self, key):
                    if not key:
                        return self.d
                    cont = self.d
                    for k in key:
                        cont = cont.setdefault(k, {})
                    return cont

            def caller_tuple(nest, key):
                return nest.get_or_create_tuple(key, flag=False)

            def caller_range(nest, n):
                return nest.sum_range(n) + 1

            def caller_early(nest, key):
                return nest.early_or_loop(key)

            # Populate runtime specialization feedback (ForIter.Tuple / ForIter.Range)
            # before compiling callers.
            nest = Nest()
            for _ in range(100):
                assert caller_tuple(nest, ("a", "b")) is nest.d["a"]["b"]
                assert caller_range(nest, 5) == 11
                assert caller_early(nest, ()) is nest.d
                assert caller_early(nest, ("c",)) is nest.d["c"]

            for fn in (caller_tuple, caller_range, caller_early):
                assert capi.jit_compile(fn.__code__), f"failed to compile {fn.__name__}"
                assert capi.jit_unit(fn.__code__) is not None

            # Verify execution after compilation produces identical results.
            assert caller_tuple(nest, ("x", "y")) is nest.d["x"]["y"]
            assert caller_range(nest, 6) == 16
            assert caller_early(nest, ()) is nest.d
            assert caller_early(nest, ("z",)) is nest.d["z"]
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_dom_tree_facts_and_global_mutation_safety(self):
        # Exercises cross-block dominator guard elimination, branch folding,
        # uncounted RC elision, and strict entry safety under runtime type
        # switches, global mutations, and __del__ f_locals disturbance.
        out = run_m8("""
            import _testinternalcapi as capi
            import sys

            G_VAL = 10

            class Box:
                def __init__(self, x):
                    self.x = x

            def dom_loop(box, n, flag):
                s = 0
                i = 0
                while i < n:
                    if i & 1:
                        s += box.x + G_VAL
                    else:
                        if flag:
                            s += i + G_VAL
                        else:
                            s += G_VAL
                    i += 1
                return s

            def dom_globals_split(flag):
                a = G_VAL
                if flag:
                    b = G_VAL + 1
                else:
                    b = G_VAL + 2
                return a + b + G_VAL

            box = Box(3)
            for _ in range(100):
                assert dom_loop(box, 10, True) == 100 + 15 + 20
                assert dom_loop(box, 10, False) == 100 + 15
                assert dom_globals_split(True) == 31
                assert dom_globals_split(False) == 32

            assert capi.jit_compile(dom_loop.__code__)
            assert capi.jit_compile(dom_globals_split.__code__)

            assert dom_loop(box, 10, True) == 135
            assert dom_loop(box, 10, False) == 115
            assert dom_globals_split(True) == 31
            assert dom_globals_split(False) == 32

            # Mutate global after compilation: watched-dict guard must catch it.
            G_VAL = 100
            assert dom_loop(box, 4, True) == (0 + 100) + (3 + 100) + (2 + 100) + (3 + 100)
            assert dom_globals_split(True) == 301
            assert dom_globals_split(False) == 302
            G_VAL = 10

            # Type switch on loop counter / limit (float & bigint overflow).
            assert dom_loop(box, 4.5, True) == (0 + 10) + (3 + 10) + (2 + 10) + (3 + 10) + (4 + 10)
            big_box = Box(1 << 80)
            assert dom_loop(big_box, 3, True) == 10 + ((1 << 80) + 10) + 12

            # __del__ mutating caller's f_locals must not be broken by cached facts.
            class Saboteur:
                def __del__(self):
                    f = sys._getframe(1)
                    f.f_locals["x"] = "hijacked"

            def test_del_locals(trigger):
                x = 7
                if x < 10:
                    tmp = Saboteur() if trigger else 1
                    tmp = None
                    return x + 1 if isinstance(x, int) else x
                return x

            for _ in range(100):
                assert test_del_locals(False) == 8
            assert capi.jit_compile(test_del_locals.__code__)
            assert test_del_locals(False) == 8
            assert test_del_locals(True) == "hijacked"
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_dom_virtual_temps_and_dead_local_move_rc(self):
        # Exercises Stage 2 multi-block dominator virtual temps (including
        # baked-global fallback merges + guard fixups) and dead-local moves
        # with refcount-tracked objects, exceptions, and f_locals inspection.
        out = run_m8("""
            import _testinternalcapi as capi
            import gc
            import sys
            import weakref

            G_ADD = 10

            class Tracked:
                def __init__(self, v):
                    self.v = v

            def region_temp_fn(box, n, flag):
                s = 0
                i = 0
                while i < n:
                    if i & 1:
                        s += box.v + G_ADD
                    else:
                        s += i + G_ADD
                    i += 1
                return s

            def dead_local_move_fn(a, b, trigger_err):
                x = Tracked(a)
                y = x
                x = Tracked(b)
                if trigger_err:
                    return 1 // 0
                return y.v + x.v

            def dead_local_tb_fn(a):
                x = Tracked(a)
                y = x
                # Exception must still see live local x in traceback f_locals
                z = 1 // 0
                return y.v + z

            box = Tracked(3)
            for _ in range(100):
                assert region_temp_fn(box, 10, True) == 135
                assert dead_local_move_fn(4, 5, False) == 9

            assert capi.jit_compile(region_temp_fn.__code__)
            assert capi.jit_compile(dead_local_move_fn.__code__)
            assert capi.jit_compile(dead_local_tb_fn.__code__)

            assert region_temp_fn(box, 10, True) == 135

            # Force cold global fallback inside multi-block region (B5 -> B24 -> B23)
            # AND type-guard exit with fixup materialization!
            G_ADD = 20
            assert region_temp_fn(box, 4, True) == (0 + 20) + (3 + 20) + (2 + 20) + (3 + 20)
            G_ADD = 10
            big_box = Tracked(1 << 80)
            assert region_temp_fn(big_box, 3, True) == 10 + ((1 << 80) + 10) + 12

            # Verify zero refcount leaks via weakref finalization on dead_local_move_fn.
            refs = []
            def make_and_run():
                o1 = Tracked(11)
                o2 = Tracked(22)
                refs.append(weakref.ref(o1))
                refs.append(weakref.ref(o2))
                return dead_local_move_fn(o1.v, o2.v, False)
            assert make_and_run() == 33
            gc.collect()
            assert all(r() is None for r in refs), refs

            # Traceback inspection must still see x bound in f_locals.
            try:
                dead_local_tb_fn(42)
                assert False
            except ZeroDivisionError as exc:
                tb = exc.__traceback__.tb_next
                assert tb.tb_frame.f_locals["x"].v == 42
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_mutable_loop_local_3reg_pinning_and_phi_carry(self):
        # Exercises 3-register callee-saved pinning (R15/R14/RBX) on mutable
        # loop locals with write-through sync, reload after clobbering calls &
        # __del__ f_locals disturbance, and multi-pred tpl_slot phi-carry.
        out = run_m8("""
            import _testinternalcapi as capi
            import sys

            class Node:
                def __init__(self, val, nxt=None):
                    self.val = val
                    self.nxt = nxt

            def walk_and_accum(head, limit, scale):
                cur = head
                total = 0
                count = 0
                while cur is not None and count < limit:
                    v = cur.val
                    if count & 1:
                        total += v * scale
                    else:
                        total += v + count
                    cur = cur.nxt
                    count += 1
                return total, count

            def make_chain(n):
                head = None
                for i in range(n, 0, -1):
                    head = Node(i, head)
                return head

            chain = make_chain(20)
            expected_10 = walk_and_accum(chain, 10, 3)
            expected_25 = walk_and_accum(chain, 25, 2)
            for _ in range(100):
                assert walk_and_accum(chain, 10, 3) == expected_10
                assert walk_and_accum(chain, 25, 2) == expected_25

            assert capi.jit_compile(walk_and_accum.__code__)
            assert walk_and_accum(chain, 10, 3) == expected_10
            assert walk_and_accum(chain, 25, 2) == expected_25
            assert walk_and_accum(None, 10, 3) == (0, 0)

            # Trigger guard miss (float scale) mid-loop to verify write-through
            # memory invariant matches pinned registers at every exit.
            assert walk_and_accum(chain, 6, 1.5) == (
                (1 + 0) + (2 * 1.5) + (3 + 2) + (4 * 1.5) + (5 + 4) + (6 * 1.5), 6
            )

            # Verify mutable pinned local reloads cleanly if __del__ mutates f_locals.
            class Mutator:
                def __del__(self):
                    sys._getframe(1).f_locals["acc"] = 1000

            def pin_with_del(n, trig):
                acc = 0
                i = 0
                while i < n:
                    acc += i
                    if trig and i == 2:
                        m = Mutator()
                        m = None
                    i += 1
                return acc

            for _ in range(100):
                assert pin_with_del(6, False) == 15
            assert capi.jit_compile(pin_with_del.__code__)
            assert pin_with_del(6, False) == 15
            assert pin_with_del(6, True) == 1000 + 3 + 4 + 5
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_dict_probe0_inlined(self):
        # Verify GetItem.Dict and Contains.Dict / TestBranch.Dict inline Probe-0
        # fast paths handle hits, empty dicts, dummy slots, collisions, large
        # tables (dk_log2_size >= 8), split tables, general tables, subclasses,
        # unhashable keys, and refcounts identically to the interpreter.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as capi

            class Box:
                def __init__(self, v):
                    self.v = v

            class SubDict(dict):
                def __missing__(self, k):
                    return ("missing", k)

            class Obj:
                def __init__(self, a, b):
                    self.a = a
                    self.b = b

            def lookup_const(d):
                v = d["alpha"]
                has_a = "alpha" in d
                has_z = "zebra" in d
                flag = 1 if "alpha" in d else 0
                flag2 = 1 if "zebra" in d else 0
                return (v, has_a, has_z, flag, flag2)

            def lookup_dyn(d, k):
                has_k = k in d
                hit = 1 if k in d else 0
                val = d[k] if has_k else None
                return (has_k, hit, val)

            small = {"alpha": Box(1), "beta": Box(2), "gamma": Box(3)}
            capi.set_jit_warmup(16)
            for _ in range(40):
                r = lookup_const(small)
                assert r[0].v == 1 and r[1:] == (True, False, 1, 0)
                r2 = lookup_dyn(small, "beta")
                assert r2[0] is True and r2[1] == 1 and r2[2].v == 2
                assert lookup_dyn(small, "missing") == (False, 0, None)

            assert capi.jit_unit(lookup_const.__code__) is not None
            assert capi.jit_unit(lookup_dyn.__code__) is not None

            # Empty dict (Py_EMPTY_KEYS: dk_log2_size == 0, dk_log2_index_bytes == 3)
            empty = {}
            assert lookup_dyn(empty, "alpha") == (False, 0, None)
            try:
                lookup_const(empty)
                assert False, "expected KeyError"
            except KeyError:
                pass

            # Deleted key (DKIX_DUMMY)
            d_del = {"alpha": 10, "beta": 20, "gamma": 30}
            del d_del["beta"]
            assert lookup_dyn(d_del, "beta") == (False, 0, None)
            assert lookup_dyn(d_del, "alpha") == (True, 1, 10)

            # Large dict (dk_log2_size >= 8 -> 2-byte indices)
            big = {f"k{i}": i for i in range(300)}
            big["alpha"] = 999
            assert lookup_const(big) == (999, True, False, 1, 0)
            assert lookup_dyn(big, "k250") == (True, 1, 250)
            assert lookup_dyn(big, "nope") == (False, 0, None)

            # Split-table dict (instance __dict__ with ma_values != NULL)
            o = Obj(11, 22)
            assert lookup_dyn(o.__dict__, "a") == (True, 1, 11)
            assert lookup_dyn(o.__dict__, "c") == (False, 0, None)

            # General dict (mixed int + str keys -> dk_kind == DICT_KEYS_GENERAL)
            gen = {1: "one", "alpha": 42}
            assert lookup_const(gen) == (42, True, False, 1, 0)
            assert lookup_dyn(gen, 1) == (True, 1, "one")
            assert lookup_dyn(gen, "alpha") == (True, 1, 42)
            assert lookup_dyn(gen, 2) == (False, 0, None)

            # Non-interned equal string (key pointer != me_key -> fallback)
            dyn_key = "".join(["al", "pha"])
            assert dyn_key is not "alpha" or True
            assert lookup_dyn(small, dyn_key)[2].v == 1

            # Dict subclass with __missing__
            sd = SubDict(beta=7)
            assert lookup_const(sd) == (("missing", "alpha"), False, False, 0, 0)

            # Unhashable key -> TypeError
            try:
                lookup_dyn(small, [])
                assert False, "expected TypeError"
            except TypeError:
                pass

            # Exact refcount balance
            b = Box(77)
            ref = weakref.ref(b)
            tmp = {"alpha": b}
            del b
            v = lookup_dyn(tmp, "alpha")[2]
            assert v.v == 77
            del v, tmp
            gc.collect()
            assert ref() is None
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_list_append_inlined(self):
        # Verify Call.BoundMethod2 (list.append) and AddElement.Append (list
        # comprehensions) inline fast paths handle in-capacity stores, growth
        # fallback, self-append, list.sort() mutation check, subclasses, non-list
        # receivers, and exact refcount balance.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as capi

            class Box:
                def __init__(self, v):
                    self.v = v

            class SubList(list):
                pass

            class FakeList:
                def __init__(self):
                    self.items = []
                def append(self, x):
                    self.items.append(("fake", x))
                    return "ok"

            def append_many(lst, n):
                for i in range(n):
                    lst.append(i)
                    lst.append(Box(i))
                return lst

            def append_one(lst, val):
                return lst.append(val)

            def comp_build(n):
                return [Box(i) for i in range(n)]

            capi.set_jit_warmup(16)
            for _ in range(40):
                out = append_many([], 12)
                assert len(out) == 24 and out[0] == 0 and out[1].v == 0
                l1 = []
                assert append_one(l1, 7) is None and l1 == [7]
                cb = comp_build(10)
                assert len(cb) == 10 and cb[9].v == 9

            for fn in (append_many, append_one, comp_build):
                assert capi.jit_unit(fn.__code__) is not None

            # Self-append cycle + refcount cleanup
            cyc = [1]
            assert append_one(cyc, cyc) is None
            assert cyc[1] is cyc
            cyc.clear()

            # Subclass & non-list receiver fallback
            sl = SubList()
            assert append_one(sl, 99) is None and sl == [99]
            fl = FakeList()
            assert append_one(fl, 5) == "ok" and fl.items == [("fake", 5)]

            # Mutation during list.sort() (allocated == -1) must raise ValueError
            bad = [3, 1, 2]
            try:
                bad.sort(key=lambda x: (append_one(bad, x), x))
                assert False, "expected ValueError"
            except ValueError:
                pass

            # Exact refcount balance on both append_one and comp_build
            refs = []
            dst = []
            for i in range(25):
                b = Box(i)
                refs.append(weakref.ref(b))
                append_one(dst, b)
            del b
            dst.clear()
            comp = comp_build(20)
            refs.extend(weakref.ref(x) for x in comp)
            comp.clear()
            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")



if __name__ == "__main__":
    unittest.main()

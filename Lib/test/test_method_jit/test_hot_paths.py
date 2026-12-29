from test.test_method_jit._support import *

@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitInlinedHotPaths(unittest.TestCase):

    def test_inline_take_call_args_and_retire_fixed(self):
        out = run_m8("""
            class Box:
                def __init__(self, x, y, z):
                    self.x = x
                    self.y = y
                    self.z = z

                def combine(self, a, b, c):
                    return self.x + self.y + self.z + a + b + c

            def dist2(x, y, z):
                return x * x + y * y + z * z

            def many_args(a, b, c, d, e, f, g, h):
                return a + b + c + d + e + f + g + h

            def recurse_chunks(n):
                if n <= 0:
                    return 0
                return 1 + recurse_chunks(n - 1)

            def call_site_respec(obj, x):
                return obj.m(x)

            class HasMethod:
                def m(self, x):
                    return x + 10

            class HasFuncAttr:
                def __init__(self):
                    self.m = lambda x: x + 20

            closed = []
            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    closed.append(self.tag)

            def retire_with_finalizer(tag):
                t = Tracked(tag)
                return t.tag + 1

            for i in range(600):
                assert dist2(1.5, 2.5, 3.5) == 20.75
                b = Box(1, 2, 3)
                assert b.combine(4, 5, i) == 15 + i
                bm = b.combine
                assert bm(4, 5, i) == 15 + i
                assert many_args(1, 2, 3, 4, 5, 6, 7, i) == 28 + i
                assert retire_with_finalizer(i) == i + 1

            assert len(closed) == 600
            # Cross datastack chunk boundaries on small-frame RetireFixed
            assert recurse_chunks(400) == 400

            # Re-specialize Call.Exact site between self_present=1 and self_present=0
            hm = HasMethod()
            hf = HasFuncAttr()
            for _ in range(300):
                assert call_site_respec(hm, 5) == 15
            for _ in range(300):
                assert call_site_respec(hf, 5) == 25
            assert call_site_respec(hm, 7) == 17

            print("OK")
        """, jit="on")
        self.assertEqual(out, "OK")

    def test_inline_poly_shape_and_poly_method(self):
        script = """
            class C0:
                def __init__(self, v):
                    self.v = v
                def f(self, x):
                    return self.v + x

            class C1:
                def __init__(self, v):
                    self.a = 0
                    self.v = v
                def f(self, x):
                    return self.v * 2 + x

            class C2:
                def __init__(self, v):
                    self.a = 0
                    self.b = 0
                    self.v = v
                def f(self, x):
                    return self.v * 3 + x

            class C3:
                def __init__(self, v):
                    self.a = 0
                    self.b = 0
                    self.c = 0
                    self.v = v
                def f(self, x):
                    return self.v * 4 + x

            class C4:
                def __init__(self, v):
                    self.v = v
                def f(self, x):
                    return self.v * 5 + x

            def m8_poly_probe(objs):
                total = 0
                for o in objs:
                    total += o.v + o.f(1)
                return total

            objs = [C0(1), C1(2), C2(3), C3(4)]
            for _ in range(300):
                assert m8_poly_probe(objs) == (1 + 2) + (2 + 5) + (3 + 10) + (4 + 17)

            # Shadowing an instance method on a PolyMethod site must miss cleanly
            shadow = C1(10)
            shadow.f = lambda x: 1000 + x
            assert m8_poly_probe([shadow]) == 10 + 1001

            # Shape change and 5th type miss
            c0 = C0(5)
            c0.extra = 99
            assert m8_poly_probe([c0, C4(6)]) == (5 + 6) + (6 + 31)
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=cfg", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off", PYTHON_JIT_WARMUP="512",
            PYTHON_METHOD_FILTER="m8_poly_probe", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        self.assertIn("[method-jit] m8_poly_probe ", err)
        self.assertNotIn("cases(fb.PolyShape", err)
        self.assertNotIn("cases(fb.PolyMethod", err)

    def test_ebb_merge_float_and_list_index(self):
        out = run_m8("""
            def m8_vec_step(v1, v2, dx, dy, dz, b1m, b2m):
                v1[0] -= dx * b2m
                v1[1] -= dy * b2m
                v1[2] -= dz * b2m
                v2[0] += dx * b1m
                v2[1] += dy * b1m
                v2[2] += dz * b1m
                return v1[-1] + v2[-1]

            v1 = [10.0, 20.0, 30.0]
            v2 = [1.0, 2.0, 3.0]
            for _ in range(300):
                s = m8_vec_step(v1, v2, 0.5, 1.0, 1.5, 0.2, 0.1)
            assert abs(v1[0] - (10.0 - 300 * 0.05)) < 1e-9
            assert abs(v2[2] - (3.0 + 300 * 0.3)) < 1e-9
            assert abs(s - (v1[2] + v2[2])) < 1e-9

            # Out-of-bounds and non-list miss
            try:
                m8_vec_step([1.0], v2, 1.0, 1.0, 1.0, 1.0, 1.0)
                assert False
            except IndexError:
                pass
            print("OK")
        """, jit="on")
        self.assertEqual(out, "OK")

    def test_inline_pure_branching_and_nested(self):
        script = """
            class Vec:
                def __init__(self, x, y, z):
                    self.x = x
                    self.y = y
                    self.z = z
                def check(self):
                    return None
                def dot(self, other):
                    other.check()
                    return self.x * other.x + self.y * other.y + self.z * other.z

            class NodeA:
                def __init__(self, flag1, flag2, flag3, d, v1, v2):
                    self.flag1 = flag1
                    self.flag2 = flag2
                    self.flag3 = flag3
                    self.d = d
                    self.v1 = v1
                    self.v2 = v2
                def is_busy(self):
                    return self.flag1 or (not self.flag2 and self.flag3)
                def pick(self):
                    if self.d == 1:
                        return self.v2
                    return self.v1

            class NodeB(NodeA):
                def __init__(self, flag1, flag2, flag3, d, v1, v2):
                    self.pad = 0
                    super().__init__(flag1, flag2, flag3, d, v1, v2)

            def m8_inline_driver(v1, v2, nodes):
                acc = 0.0
                for _ in range(5):
                    acc += v1.dot(v2)
                cnt = 0
                for n in nodes:
                    if n.is_busy():
                        cnt += n.pick()
                return acc, cnt

            v1 = Vec(1.5, 2.5, 3.5)
            v2 = Vec(2.0, 3.0, 4.0)
            nodes = [
                NodeA(True, True, False, 1, 10, 20),
                NodeB(False, False, True, 0, 30, 40),
                NodeA(False, True, True, 1, 50, 60),
                NodeB(False, False, False, 0, 70, 80),
            ]
            # Warm callees first so feedback is specialized before driver compiles
            for _ in range(300):
                a, c = m8_inline_driver(v1, v2, nodes)
                assert abs(a - 5.0 * (1.5 * 2.0 + 2.5 * 3.0 + 3.5 * 4.0)) < 1e-9
                assert c == 50

            # Guard-miss fallbacks: int dot product and extra attribute shape change
            vi = Vec(1, 2, 3)
            vj = Vec(4, 5, 6)
            a2, c2 = m8_inline_driver(vi, vj, nodes)
            assert a2 == 5 * 32 and c2 == 50

            n_mut = NodeA(True, False, False, 1, 1, 77)
            n_mut.extra = 999
            _, c3 = m8_inline_driver(v1, v2, [n_mut])
            assert c3 == 77
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=all", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off", PYTHON_JIT_WARMUP="512",
            PYTHON_METHOD_FILTER="m8_inline_driver", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        self.assertIn("[method-jit:inline] m8_inline_driver", err)
        self.assertIn("-> Vec.dot", err)
        self.assertIn("-> NodeA.is_busy", err)
        self.assertIn("-> NodeA.pick", err)

    def test_inline_attrwrite_commit_and_del_safety(self):
        out = run_m8("""
            import gc, weakref

            class State:
                def __init__(self, a, b, c):
                    self.a = a
                    self.b = b
                    self.c = c
                def reset_three(self):
                    self.a = False
                    self.b = False
                    self.c = True
                    return self
                def inc_and_get(self):
                    self.a += 1
                    return self.a

            class Pair:
                def __init__(self, left, right):
                    self.left = left
                    self.right = right
                def write_both(self, x, y):
                    self.left.a = x
                    self.right.a = y
                    return self.right.a

            def m8_attrwrite_driver(s, p):
                r1 = s.reset_three()
                r2 = p.write_both(10, 20)
                return r1, r2

            s = State(True, True, False)
            l = State(1, 2, 3)
            r = State(4, 5, 6)
            p = Pair(l, r)
            for _ in range(300):
                r1, r2 = m8_attrwrite_driver(s, p)
                assert r1 is s and s.a is False and s.b is False and s.c is True
                assert r2 == 20 and l.a == 10 and r.a == 20

            # Two-phase atomicity: if the 2nd write misses/raises, the 1st must
            # execute through the un-inlined fallback with exact Python order.
            class ReadOnly:
                @property
                def a(self):
                    return 0
            l.a = 111
            p_bad = Pair(l, ReadOnly())
            try:
                m8_attrwrite_driver(s, p_bad)
                assert False
            except AttributeError:
                pass
            assert l.a == 10

            # Adversarial __del__ on overwritten value before trailing read
            del_fired = []
            class Watcher:
                def __init__(self, target):
                    self.target = target
                def __del__(self):
                    del_fired.append(1)
                    self.target.a = 999

            def m8_trailing_driver(holder, val):
                return holder.swap_and_read(val)

            class Holder:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y
                def swap_and_read(self, val):
                    self.x = val
                    return self.y

            h = Holder(1, 2)
            for _ in range(300):
                assert m8_trailing_driver(h, 42) == 2

            # Now put a counted Watcher in h.x whose __del__ mutates h.y!
            class MutWatcher:
                def __init__(self, target):
                    self.target = target
                def __del__(self):
                    del_fired.append("mut")
                    self.target.y = 777
            h.x = MutWatcher(h)
            res = m8_trailing_driver(h, 123)
            assert res == 777, f"expected 777 from __del__ side effect, got {res}"
            assert "mut" in del_fired

            # Verify no refcount leak on overwritten heap objects
            class Token:
                pass
            tok = Token()
            wr = weakref.ref(tok)
            h.x = tok
            del tok
            assert m8_trailing_driver(h, 0) == 777
            gc.collect()
            assert wr() is None
            print("OK")
        """, jit="on")
        self.assertEqual(out, "OK")

    def test_inline_traceback_func_version_and_recursion(self):
        script = """
            import sys, traceback

            def callee_div(a, b):
                return a / b

            def m8_tb_caller(a, b):
                return callee_div(a, b)

            for _ in range(300):
                assert m8_tb_caller(10.0, 2.0) == 5.0

            try:
                m8_tb_caller(1.0, 0.0)
                assert False
            except ZeroDivisionError as exc:
                frames = [(f.f_code.co_name, f.f_lineno)
                          for f, _ in traceback.walk_tb(exc.__traceback__)]
                print("TB:", frames[-2][0], frames[-1][0])

            # Monkey-patch callee.__code__ -> func_version guard must invalidate
            def v1(x):
                return x + 1
            def v2(x):
                return x + 100
            def m8_patch_caller(x):
                return v1(x)
            for _ in range(300):
                assert m8_patch_caller(5) == 6
            v1.__code__ = v2.__code__
            assert m8_patch_caller(5) == 105

            # Recursion limit with inlined leaf callee
            def leaf(x):
                return x + 1
            def rec(n):
                if n <= 0:
                    return leaf(0)
                return rec(n - 1) + leaf(n)
            for _ in range(300):
                assert rec(3) == 1 + 2 + 3 + 4
            old_limit = sys.getrecursionlimit()
            sys.setrecursionlimit(60)
            try:
                try:
                    rec(200)
                    assert False
                except RecursionError:
                    pass
            finally:
                sys.setrecursionlimit(old_limit)
            print("OK")
        """
        out_on = run_m8(script, jit="on")
        out_off = run_m8(script, jit="off")
        self.assertEqual(out_on, out_off)
        self.assertIn("TB: m8_tb_caller callee_div", out_on)

    def test_inline_monitoring_and_settrace(self):
        out = run_m8("""
            import sys

            def target_leaf(x):
                y = x + 1
                return y * 2

            def m8_mon_caller(x):
                return target_leaf(x)

            # Warm and compile caller with target_leaf inlined
            for _ in range(300):
                assert m8_mon_caller(10) == 22

            # 1. Local sys.monitoring event ONLY on target_leaf (caller unobserved!)
            seen = []
            tool_id = 4
            sys.monitoring.use_tool_id(tool_id, "m8_inline_test")
            try:
                def on_start(code, offset):
                    seen.append(code.co_name)
                sys.monitoring.register_callback(
                    tool_id, sys.monitoring.events.PY_START, on_start)
                sys.monitoring.set_local_events(
                    tool_id, target_leaf.__code__, sys.monitoring.events.PY_START)
                assert m8_mon_caller(5) == 12
                assert m8_mon_caller(6) == 14
                assert seen == ["target_leaf", "target_leaf"], f"seen={seen}"
            finally:
                sys.monitoring.set_local_events(tool_id, target_leaf.__code__, 0)
                sys.monitoring.register_callback(
                    tool_id, sys.monitoring.events.PY_START, None)
                sys.monitoring.free_tool_id(tool_id)

            # 2. sys.settrace must observe call & return inside target_leaf
            traced = []
            def tracer(frame, event, arg):
                if frame.f_code.co_name == "target_leaf":
                    traced.append((event, frame.f_code.co_name))
                return tracer
            sys.settrace(tracer)
            try:
                assert m8_mon_caller(7) == 16
            finally:
                sys.settrace(None)
            assert ("call", "target_leaf") in traced, f"traced={traced}"
            assert ("return", "target_leaf") in traced, f"traced={traced}"
            print("OK")
        """, jit="on")
        self.assertEqual(out, "OK")

    def test_inline_bound_method_refcounts_and_aliasing(self):
        out = run_m8("""
            import gc, sys, weakref

            class Box:
                def __init__(self, val):
                    self.val = val
                def get(self, extra):
                    return self.val

            def m8_bound_alias(b, payload):
                m = b.get
                # Temporary bound method + dst aliasing + borrowed return
                m = m(payload)
                return m

            class Obj:
                pass

            o = Obj()
            b = Box(o)
            p = Obj()
            for _ in range(300):
                assert m8_bound_alias(b, p) is o

            rc_o_before = sys.getrefcount(o)
            rc_p_before = sys.getrefcount(p)
            rc_b_before = sys.getrefcount(b)
            for _ in range(500):
                res = m8_bound_alias(b, p)
                assert res is o
            del res
            assert sys.getrefcount(o) == rc_o_before
            assert sys.getrefcount(p) == rc_p_before
            assert sys.getrefcount(b) == rc_b_before

            # Temporary Box + Obj must be freed cleanly (no leaked refs)
            o2 = Obj()
            wr = weakref.ref(o2)
            b2 = Box(o2)
            assert m8_bound_alias(b2, Obj()) is o2
            del b2, o2
            gc.collect()
            assert wr() is None
            print("OK")
        """, jit="on")
        self.assertEqual(out, "OK")

    def test_inline_push_head_init_image_and_retire_fixed(self):
        out = run_m8("""
            import gc, weakref

            # nconst = 5 (<= 6), nlocals = 6 (<= 8): hits inline InitImage,
            # inline frame.PushHead, and inline own.RetireFixed.
            def m8_medium_callee(a, b, c):
                x = a + 100
                y = b + 200
                z = c + 300
                if x < 0:
                    raise ValueError("neg")
                return x + y + z + 400 + 500

            def m8_medium_caller(n):
                total = 0
                for i in range(n):
                    total += m8_medium_callee(i, i + 1, i + 2)
                return total

            for _ in range(50):
                assert m8_medium_caller(20) == sum(3 * i + 1503 for i in range(20))

            # Verify exception unwind and object cleanup in nlocals <= 8, nconst > 0
            class Sentinel:
                pass
            def m8_obj_frame(a, b, c, d):
                s1 = (a, "c1")
                s2 = (b, "c2")
                s3 = (c, "c3")
                s4 = (d, "c4")
                if a is None:
                    raise RuntimeError("boom")
                return s1[1] + s2[1] + s3[1] + s4[1]

            s = Sentinel()
            wr = weakref.ref(s)
            for _ in range(300):
                assert m8_obj_frame(s, s, s, s) == "c1c2c3c4"
            try:
                m8_obj_frame(None, s, s, s)
                assert False
            except RuntimeError:
                pass
            del s
            gc.collect()
            assert wr() is None
            print("OK")
        """, jit="on")
        self.assertEqual(out, "OK")

    def test_ebb_merged_word_diversion_and_gate(self):
        # Regression test: a specializable word merged into a straight-line EBB
        # whose head word has needs_gate == 0 must inherit the EBB head's body
        # gate so specialization rewrites inside the loop divert cleanly instead
        # of executing stale specialized feedback.
        out = run_m8("""
            import _testinternalcapi as t
            t.set_jit_warmup(4)

            class A:
                def __init__(self, x):
                    self.x = x

            class B:
                def __init__(self, x):
                    self.pad = 0
                    self.x = x

            class C:
                def __init__(self, x):
                    self.p1 = 0
                    self.p2 = 0
                    self.x = x

            def ebb_loop(objs, trigger):
                s = 0
                i = 0
                n = len(objs)
                while i < n:
                    # Non-specializable local move / constant ops before
                    # specializable GetAttr and Add inside the same merged EBB.
                    cur = objs[i]
                    step = 1
                    val = cur.x
                    if trigger is not None and i == 5:
                        # Re-enter ebb_loop recursively with a different shape so
                        # cur.x specializes/rewrites while the outer loop frame is
                        # live in the compiled unit!
                        s += ebb_loop(trigger, None)
                    s += val
                    i += step
                return s

            # Compile with monomorphic A (GetAttr.Shape)
            as_list = [A(i) for i in range(20)]
            bs_list = [B(i * 10) for i in range(40)]
            cs_list = [C(i * 100) for i in range(40)]
            for _ in range(10):
                assert ebb_loop(as_list, None) == sum(range(20))

            # Trigger re-specialization inside recursive call while outer frame
            # continues in the same unit across EBB boundary.
            expected = sum(range(20)) + sum(i * 10 for i in range(40))
            assert ebb_loop(as_list, bs_list) == expected
            expected2 = sum(i * 10 for i in range(40)) + sum(i * 100 for i in range(40))
            assert ebb_loop(bs_list, cs_list) == expected2
            # Mix all three shapes in one pass
            mixed = [A(1), B(2), C(3)] * 10
            assert ebb_loop(mixed, None) == 60
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_code_budget_recovers_after_reclaim(self):
        # Verify jit_code_budget tracks live compiled bytes and lowers warmup
        # back to base once dead units are reclaimed.  Keep the budget well
        # above the driver <module> unit (~16 KB) so reclaiming the generated
        # f{i} units deterministically drops live bytes back under budget
        # regardless of per-compiler code-size differences.
        res = script_helper.assert_python_ok(
            "-S", "-c", textwrap.dedent("""
                import _testinternalcapi as t
                body = "\\n".join(f"        s += j + {k}" for k in range(12))
                t.set_jit_warmup(2)
                w_start = t.jit_stats()["warmup"]
                nss = []
                for i in range(40):
                    ns = {}
                    exec(f"def f{i}(n):\\n    s = {i}\\n    for j in range(n):\\n{body}\\n    return s\\n", ns)
                    fn = ns[f"f{i}"]
                    for _ in range(10):
                        fn(5)
                    nss.append(ns)
                    if t.jit_stats()["warmup"] >= 5000:
                        break
                w_over = t.jit_stats()["warmup"]
                for d in nss:
                    d.clear()
                del nss, fn, ns, d
                t.trace_reclaim()
                w_after = t.jit_stats()["warmup"]
                print(w_start, w_over, w_after)
            """),
            PYTHON_JIT="on", PYTHON_TRACE="off",
            PYTHON_JIT_WARMUP="10000", PYTHON_JIT_WARMUP_OVER="5000",
            PYTHON_JIT_CODE_BUDGET="65536", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "2 5000 2")

    def test_interpreter_rejoin_after_unlowered_words(self):
        # After an unlowered word (e.g. Build.List with >16 items or
        # Binary.Generic) runs in the interpreter, execution rejoins the
        # compiled method-JIT unit at the next compiled word without bouncing
        # on adjacent unlowered words.
        out = run_m8("""
            import sys, _testinternalcapi as t

            def after_unlowered(a, b, c):
                # 18-element list exceeds the inline span cap (16) -> unlowered.
                big1 = [a, b, c, a, b, c, a, b, c, a, b, c, a, b, c, a, b, c]
                # Adjacent unlowered 18-element list -> must not ping-pong.
                big2 = [c, b, a, c, b, a, c, b, a, c, b, a, c, b, a, c, b, a]
                active = sys._jit.is_active()
                return len(big1) + len(big2), active

            # Compile with jit=always
            assert after_unlowered(1, 2, 3) == (36, True)
            u = t.jit_unit(after_unlowered.__code__)
            assert u is not None and u["published"]
            gap_lists = [w for w, (arm, how) in u["plans"].items()
                         if arm == "Build.List" and how == "gap"]
            assert len(gap_lists) == 2, u["plans"]

            s0 = t.jit_stats()["exits"]
            for _ in range(50):
                n, active = after_unlowered(1, 2, 3)
                assert n == 36 and active is True
            s1 = t.jit_stats()["exits"]
            rejoins = s1["rejoin"] - s0["rejoin"]
            interps = s1["interpret"] - s0["interpret"]
            # Two adjacent unlowered Build.List words cause 2 exits and 1 rejoin
            # after the second word (no bounce between the first and second).
            assert rejoins >= 50, (rejoins, interps)
            assert interps <= 110, (rejoins, interps)
            print("OK")
        """, jit="always", trace="off")
        self.assertEqual(out, "OK")

    def test_lowered_trap_ops_and_refcounts(self):
        # Verify Build.Tuple/List/Set/Map, Function.Make, BuildSlice.Generic,
        # BuildText.Join, CellStore.Set, CellDelete.Unbind, GetAttr.Generic,
        # GetItem.Generic, CallEx.*, and Awaitable.Await compile natively and
        # preserve exceptions, custom dunders, and refcount/GC balance.
        out = run_m8("""
            import asyncio, gc, sys, weakref, _testinternalcapi as t

            destroyed = 0
            class Tracked:
                def __init__(self, v):
                    self.v = v
                def __hash__(self):
                    return hash(self.v)
                def __eq__(self, other):
                    return isinstance(other, Tracked) and self.v == other.v
                def __del__(self):
                    global destroyed
                    destroyed += 1

            class CustomAttrItem:
                def __getattr__(self, name):
                    if name == "dyn":
                        return 42
                    raise AttributeError(name)
                def __getitem__(self, key):
                    if key == "bad":
                        raise KeyError(key)
                    return key * 10

            def exercise_containers_and_cells(a, b, fn, args, kw):
                # Empty and small containers, plus local aliasing
                e_l = []
                e_d = {}
                lst = [a, b]
                lst = [lst, a]
                tup = (a, b)
                tup = (tup, b)
                st = {a, b}
                mp = {a: b, b: a}
                sl = slice(a, b, 1)
                txt = f"{a}-{b}"
                cell_val = a
                def make_inner(d=b):
                    return cell_val + d
                cell_val = b
                got = make_inner()
                del cell_val
                called = fn(*args, **kw)
                return (e_l, e_d, lst, tup, st, mp, sl, txt, got, called)

            def exercise_generic_attr_item(obj, k):
                return obj.dyn + obj[k]

            async def inner_coro(x):
                return x + 1

            async def exercise_await(x):
                return await inner_coro(x)

            def target_py(*args, **kw):
                return sum(args) + kw.get("k", 0)

            # Check GetAttr.Generic and GetItem.Generic compile on first call
            # (before specialization) and stay compiled across custom dunders.
            assert exercise_generic_attr_item(CustomAttrItem(), 3) == 72
            u_ai = t.jit_unit(exercise_generic_attr_item.__code__)
            assert u_ai is not None and u_ai["published"]
            ai_compiled = {arm for arm, how in u_ai["plans"].values() if how == "compiled"}
            assert "GetAttr.Generic" in ai_compiled, u_ai["plans"]
            assert "GetItem.Generic" in ai_compiled, u_ai["plans"]

            # Exercise multiple distinct receiver types on GetAttr/GetItem
            other_types = [
                type(f"Dyn{i}", (CustomAttrItem,), {}) for i in range(6)
            ]
            for _ in range(5):
                res = exercise_containers_and_cells(1, 2, target_py, (3, 4), {"k": 5})
                assert res[0] == [] and res[1] == {}
                assert res[2] == [[1, 2], 1]
                assert res[3] == ((1, 2), 2)
                assert res[4] == {1, 2}
                assert res[5] == {1: 2, 2: 1}
                assert res[6] == slice(1, 2, 1)
                assert res[7] == "1-2"
                assert res[8] == 4
                assert res[9] == 12
                # Exercise CallEx.NonPy path with a C builtin
                res2 = exercise_containers_and_cells(1, 2, max, (3, 9), {})
                assert res2[9] == 9
                for cls in other_types:
                    assert exercise_generic_attr_item(cls(), 3) == 72
                assert asyncio.run(exercise_await(41)) == 42

            # Verify target ops compiled (no gaps)
            u = t.jit_unit(exercise_containers_and_cells.__code__)
            assert u is not None and u["published"]
            compiled_arms = {arm for arm, how in u["plans"].values() if how == "compiled"}
            for expected in ("Build.Tuple", "Build.List", "Build.Set", "Build.Map",
                             "Function.Make", "BuildText.Join",
                             "CellStore.Set", "CellDelete.Unbind"):
                assert expected in compiled_arms, (expected, u["plans"])
            assert any(arm.startswith("CallEx.") for arm in compiled_arms), u["plans"]

            u_aw = t.jit_unit(exercise_await.__code__)
            assert u_aw is not None and u_aw["published"]
            aw_compiled = {arm for arm, how in u_aw["plans"].values() if how == "compiled"}
            assert "Awaitable.Await" in aw_compiled, u_aw["plans"]

            # Exception & refcount balance on Build.Map/Set, GetAttr/GetItem, CallEx
            refs = []
            def fail_paths(mode):
                t1 = Tracked(1)
                t2 = Tracked(2)
                refs.append(weakref.ref(t1))
                refs.append(weakref.ref(t2))
                if mode == "map":
                    return {[1]: t1, t2: 2}
                if mode == "set":
                    return {t1, [2], t2}
                if mode == "attr":
                    return CustomAttrItem().missing
                if mode == "item":
                    return CustomAttrItem()["bad"]
                if mode == "callex":
                    return target_py(*123)
                if mode == "cell":
                    x = t1
                    def f(): return x
                    del x
                    return f()

            for mode, exc in (("map", TypeError), ("set", TypeError),
                              ("attr", AttributeError), ("item", KeyError),
                              ("callex", TypeError), ("cell", NameError)):
                for _ in range(3):
                    try:
                        fail_paths(mode)
                        assert False, mode
                    except exc:
                        pass

            gc.collect()
            alive = sum(1 for r in refs if r() is not None)
            assert alive == 0, f"leaked {alive} objects"
            assert destroyed == len(refs), (destroyed, len(refs))
            print("OK")
        """, jit="always", trace="off")
        self.assertEqual(out, "OK")

    def test_rejoin_respects_monitoring_and_settrace(self):
        # Enabling sys.monitoring or sys.settrace must retire the unit and
        # observe every line after an unlowered op (never rejoining into JIT).
        out = run_m8("""
            import sys, _testinternalcapi as t

            def work(a):
                big = [a, a, a, a, a, a, a, a, a, a, a, a, a, a, a, a, a, a]
                active_after = sys._jit.is_active()
                x = len(big) + 1
                y = x * 2
                return y, active_after

            for _ in range(5):
                assert work(1) == (38, True)
            assert t.jit_unit(work.__code__) is not None

            seen_lines = []
            def tracer(frame, event, arg):
                if frame.f_code is work.__code__ and event == "line":
                    seen_lines.append(frame.f_lineno)
                return tracer

            sys.settrace(tracer)
            try:
                val, active = work(2)
                assert val == 38 and active is False
            finally:
                sys.settrace(None)
            assert len(seen_lines) >= 5, seen_lines

            tool_id = sys.monitoring.DEBUGGER_ID
            mon_lines = []
            sys.monitoring.use_tool_id(tool_id, "test_rejoin")
            try:
                sys.monitoring.register_callback(
                    tool_id, sys.monitoring.events.LINE,
                    lambda code, line: mon_lines.append(line)
                )
                sys.monitoring.set_local_events(
                    tool_id, work.__code__, sys.monitoring.events.LINE
                )
                val, active = work(3)
                assert val == 38 and active is False
            finally:
                sys.monitoring.set_local_events(tool_id, work.__code__, 0)
                sys.monitoring.free_tool_id(tool_id)
            assert len(mon_lines) >= 5, mon_lines
            print("OK")
        """, jit="always", trace="off")
        self.assertEqual(out, "OK")


if __name__ == "__main__":
    unittest.main()

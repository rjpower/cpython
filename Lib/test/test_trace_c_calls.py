"""Tests for C-method, builtin, class, and Python call lowering in traces."""

import collections
import gc
import math
import subprocess
import sys
import unittest
import weakref

from test.support import script_helper


WARMUP = 2000


class TraceCCallTests(unittest.TestCase):
    """Exercise C-method/builtin/class/Python call fast paths and deopts."""

    def test_meth_noargs_descriptor_and_builtin(self):
        def run(items):
            out = []
            for s in items:
                out.append(s.upper())
            return out

        data = ["abc", "def", "ghi"] * 100
        for _ in range(30):
            res = run(data)
        self.assertEqual(res[:3], ["ABC", "DEF", "GHI"])
        self.assertEqual(len(res), 300)

        # Dynamic METH_NOARGS builtin (bound deque.copy)
        d = collections.deque([1, 2, 3])
        copy_fn = d.copy
        def run_builtin_noargs(fn, n):
            total = 0
            for _ in range(n):
                c = fn()
                total += len(c)
            return total

        self.assertEqual(run_builtin_noargs(copy_fn, WARMUP), 3 * WARMUP)

    def test_meth_o_descriptor_and_builtin(self):
        def run_desc_o(n):
            d = collections.deque()
            for i in range(n):
                d.append(i)
            return len(d), d[-1]

        self.assertEqual(run_desc_o(WARMUP), (WARMUP, WARMUP - 1))

        # Bound CFunction METH_O / METH_VALUE (like mako's context.write)
        def run_bound_o(n):
            d = collections.deque()
            append = d.append
            for i in range(n):
                append("x")
                append(i)
            return len(d)

        self.assertEqual(run_bound_o(WARMUP), 2 * WARMUP)

        # Module builtin METH_O (math.fabs / id)
        def run_mod_o(n):
            acc = 0.0
            for i in range(n):
                acc += math.fabs(-float(i % 7))
            return acc

        self.assertEqual(run_mod_o(WARMUP), sum(float(i % 7) for i in range(WARMUP)))

    def test_meth_fastcall_and_value_arities(self):
        # 1, 2, 3, and 4 args (temps and locals) plus >4 args vector fallback
        def run_descriptor_arities(n):
            d = {"a": 1, "b": 2}
            s = "a-b-c-d-e"
            k = "a"
            default = 99
            total = 0
            for i in range(n):
                # 1 arg (local), 2 args (local + temp, local + local)
                total += d.get(k)
                total += d.get("missing", default)
                total += d.get(k, 0)
                # 2 args and 3 args on METH_VALUE|METH_KEYWORDS (str.replace)
                r1 = s.replace("-", "+")
                r2 = s.replace("-", "+", 2)
                total += len(r1) + len(r2)
            return total

        expected_per = 1 + 99 + 1 + len("a+b+c+d+e") + len("a+b+c-d-e")
        self.assertEqual(run_descriptor_arities(WARMUP), expected_per * WARMUP)

        # Builtin with >4 args (fallback to _PyEval_call_vector)
        def run_many_args(n):
            acc = 0
            for i in range(n):
                acc += max(1, 2, 3, 4, 5, i % 10)
            return acc

        self.assertEqual(
            run_many_args(WARMUP),
            sum(max(5, i % 10) for i in range(WARMUP)),
        )

    def test_meth_value_keywords_chained(self):
        # Mirrors mako's legacy_html_escape pattern (5x str.replace in inlined callee)
        def escape(s):
            return (
                s.replace("&", "&amp;")
                .replace(">", "&gt;")
                .replace("<", "&lt;")
                .replace("'", "&#39;")
                .replace('"', "&#34;")
            )

        def render(n):
            buf = collections.deque()
            write = buf.append
            for i in range(n):
                write("<td>")
                write(escape(str(i) + "<&>\"'"))
                write("</td>")
            return "".join(buf)

        out = render(WARMUP)
        self.assertTrue(out.startswith("<td>0&lt;&amp;&gt;&#34;&#39;</td>"))
        self.assertTrue(out.endswith(f"<td>{WARMUP - 1}&lt;&amp;&gt;&#34;&#39;</td>"))

    def test_builtin_class_and_exact_callees(self):
        def run_exact_callees(n, fn_str, fn_type, fn_tuple, fn_cls):
            total = 0
            for i in range(n):
                s = fn_str(i)
                t = fn_type(s)
                tup = fn_tuple([i, i + 1])
                b = fn_cls(3)
                total += len(s) + (t is str) + len(tup) + len(b)
            return total

        expected = sum(len(str(i)) + 1 + 2 + 3 for i in range(WARMUP))
        self.assertEqual(run_exact_callees(WARMUP, str, type, tuple, bytearray), expected)

        # Deopt when callable changes away from str / type / tuple / builtin class
        class CustomCallable:
            def __call__(self, x):
                return "custom"

        self.assertEqual(
            run_exact_callees(5, CustomCallable(), lambda x: str, lambda x: (1, 2), lambda x: b"abc"),
            5 * (len("custom") + 1 + 2 + 3),
        )

    def test_descriptor_type_mismatch_deopt(self):
        class MyStr(str):
            def replace(self, old, new, count=-1):
                return "SUB:" + super().replace(old, new, count)

        class Fake:
            def replace(self, old, new):
                return f"FAKE:{old}->{new}"

        def call_replace(items):
            out = []
            for x in items:
                out.append(x.replace("a", "b"))
            return out

        warm = ["aba"] * WARMUP
        res_warm = call_replace(warm)
        self.assertEqual(res_warm[-1], "bbb")

        # Subclass and unrelated class after warmup must deopt cleanly
        mixed = ["aba"] * 200 + [MyStr("aba"), Fake(), "aba"]
        res = call_replace(mixed)
        self.assertEqual(res[-3], "SUB:bbb")
        self.assertEqual(res[-2], "FAKE:a->b")
        self.assertEqual(res[-1], "bbb")

        # Direct unbound descriptor call with wrong receiver type must raise TypeError
        def call_unbound_descr(fn, receivers):
            out = []
            for r in receivers:
                out.append(fn(r, "a", "b"))
            return out

        self.assertEqual(call_unbound_descr(str.replace, ["a"] * WARMUP)[-1], "b")
        with self.assertRaises(TypeError):
            call_unbound_descr(str.replace, ["a"] * 100 + [123])

    def test_callable_change_deopt_and_polymorphic_calls(self):
        def call_fn(fns, x):
            acc = []
            for fn in fns:
                acc.append(fn(x))
            return acc

        # Warm up on builtin METH_O/METH_VALUE, then switch to Python fn,
        # bound Python method, descriptor, and another builtin
        class Adder:
            def __init__(self, delta):
                self.delta = delta
            def add(self, v):
                return v + self.delta

        adder = Adder(10)
        py_fn = lambda v: v * 2
        fns = [abs] * WARMUP + [py_fn, adder.add, str, int, float, abs]
        res = call_fn(fns, -5)
        self.assertEqual(res[-6:], [-10, 5, "-5", -5, -5.0, 5])

        # Polymorphic exact & default & kwargs Python calls
        def f_exact(a, b):
            return a + b

        def f_default(a, b=10, c=20):
            return a + b + c

        def f_varargs(a, *args, **kwargs):
            return a + sum(args) + kwargs.get("k", 0)

        class PolyObj:
            def m1(self, x):
                return x + 1
            def m2(self, x, y=5):
                return x + y

        po = PolyObj()
        poly_fns = [f_exact, f_default, po.m2]
        def run_poly(n):
            total = 0
            for i in range(n):
                fn = poly_fns[i % 3]
                total += fn(i, 3)
                total += f_default(i)
                total += f_default(i, c=4)
                total += f_varargs(i, 1, 2, k=3)
                total += po.m1(i)
            return total

        expected = sum(
            (i + 3 if i % 3 == 0 else (i + 3 + 20 if i % 3 == 1 else i + 3))
            + (i + 30)
            + (i + 14)
            + (i + 6)
            + (i + 1)
            for i in range(WARMUP)
        )
        self.assertEqual(run_poly(WARMUP), expected)

    def test_exception_inside_c_method(self):
        def run_caught(items):
            ok = 0
            errs = 0
            for s in items:
                try:
                    ok += s.index("x")
                except ValueError:
                    errs += 1
            return ok, errs

        items = ["ax"] * WARMUP + ["no_match", "bx", "nope"]
        self.assertEqual(run_caught(items), (WARMUP + 1, 2))

        # Uncaught exception propagates with intact args/refcounts
        def run_uncaught(items):
            total = 0
            for x in items:
                total += len("a".replace(x, "b"))
            return total

        self.assertEqual(run_uncaught(["a"] * WARMUP), WARMUP)
        with self.assertRaises(TypeError):
            run_uncaught(["a"] * 100 + [42])

    def test_reentrant_c_method_calling_python_and_mutating_local(self):
        # 1. Re-entrant list.sort with Python key function
        def run_sort(n):
            total = 0
            for i in range(n):
                lst = [3, 1, 2]
                lst.sort(key=lambda x: -x)
                total += lst[0]
            return total

        self.assertEqual(run_sort(WARMUP), 3 * WARMUP)

        # 2. Re-entrant C method mutating a caller's local variable during call
        # Ensures local arguments are snapshotted safely and never aliased to
        # frame->slots when mutated by a Python callback.
        class Mutator:
            def __init__(self, new_val):
                self.new_val = new_val
            def __index__(self):
                frame = sys._getframe(1)
                frame.f_locals["count"] = self.new_val
                return 1

        def run_local_snapshot(n):
            s = "a-a-a"
            old = "-"
            new = "+"
            out = None
            for i in range(n):
                count = 1
                if i == n - 1:
                    m = Mutator(99)
                    out = s.replace(old, new, m)
                else:
                    out = s.replace(old, new, count)
            return out

        self.assertEqual(run_local_snapshot(WARMUP), "a+a-a")

    def test_recursion_limit_inside_c_method(self):
        # C method (str.join -> map -> str -> __str__) must honor recursion limit
        class RecursiveStr:
            def __str__(self):
                return "".join(map(str, [self]))

        def trigger_in_trace(n, trigger_at):
            items = ["a"] * n
            items[trigger_at] = RecursiveStr()
            acc = 0
            for x in items:
                acc += len(str(x))
            return acc

        with self.assertRaises(RecursionError):
            trigger_in_trace(WARMUP + 10, WARMUP + 5)

        # Also test direct C-recursion via functools/map/list.sort
        def recurse_via_sort(depth):
            lst = [2, 1]
            def key(x):
                return recurse_via_sort(depth + 1)
            lst.sort(key=key)

        with self.assertRaises(RecursionError):
            recurse_via_sort(0)

    def test_refcount_balance_across_c_calls_and_exceptions(self):
        class Tracked:
            pass

        def run_loop(n):
            d = collections.deque()
            append = d.append
            for i in range(n):
                obj = Tracked()
                append(obj)
                d.pop()
            return len(d)

        # Warm up and verify all Tracked instances are immediately collected
        self.assertEqual(run_loop(WARMUP), 0)
        refs = []
        def run_tracked(n):
            d = collections.deque()
            append = d.append
            for _ in range(n):
                t = Tracked()
                refs.append(weakref.ref(t))
                append(t)
                d.pop()
                try:
                    "abc".replace(t, "x")
                except TypeError:
                    pass

        run_tracked(WARMUP)
        gc.collect()
        alive = sum(1 for r in refs if r() is not None)
        self.assertEqual(alive, 0)

    def test_int_and_float_descriptor_calls(self):
        # Inline int and inline float method descriptors (d_type == int/float)
        def run_numeric_methods(n):
            total = 0
            for i in range(1, n + 1):
                total += i.bit_length()
                f = float(i) + 0.5
                if not f.is_integer():
                    total += 1
            return total

        expected = sum(i.bit_length() + 1 for i in range(1, WARMUP + 1))
        self.assertEqual(run_numeric_methods(WARMUP), expected)

    def test_meth_value_all_arities_0_to_4_and_overflow(self):
        # Exercises direct call.CValue0..4 for descriptors and builtins plus >4 arg fallback
        def run_all_arities(n):
            base_list = [1, 2, 3, 2]
            copy_fn = base_list.copy
            d = {"a": 10, "b": 20}
            get_fn = d.get
            s = "a-b-c-d"
            acc = 0
            for i in range(n):
                # 0-arg descriptor & bound builtin (METH_VALUE|METH_NOARGS)
                c1 = base_list.copy()
                c2 = copy_fn()
                # 1-arg descriptor & bound builtin (METH_VALUE|METH_O & METH_VALUE)
                c1.append(i)
                acc += get_fn("a")
                # 2-arg descriptor & builtin (METH_VALUE)
                r2 = s.replace("-", "+")
                acc += int(math.ldexp(1.5, i % 4))
                # 3-arg descriptor & builtin (METH_VALUE)
                r3 = s.replace("-", "+", 2)
                idx = base_list.index(2, 1, 4)
                f3 = math.fma(float(i % 5), 2.0, 1.0)
                # 4-arg builtin (call.CValue4) & 5-arg builtin (>4 fallback)
                m4 = max(1, 2, 3, i % 7)
                m5 = max(1, 2, 3, 4, i % 7)
                # METH_FASTCALL|METH_KEYWORDS builtin fallback (sorted positional)
                sr = sorted([3, 1, 2])
                acc += len(c1) + len(c2) + len(r2) + len(r3) + idx + int(f3) + m4 + m5 + sr[0]
            return acc

        expected = sum(
            10
            + int(math.ldexp(1.5, i % 4))
            + 5 + 4 + 7 + 7 + 1 + int(math.fma(float(i % 5), 2.0, 1.0))
            + max(3, i % 7) + max(4, i % 7) + 1
            for i in range(WARMUP)
        )
        self.assertEqual(run_all_arities(WARMUP), expected)

    def test_meth_static_and_inline_args(self):
        # METH_VALUE|METH_STATIC builtin (str.maketrans) must pass NULL self, not m_self,
        # and inline int/float args & receivers must work cleanly across direct calls.
        def run_static_and_inline(n):
            maketrans = str.maketrans
            d = {1: 10, 2: 20}
            lst = []
            append = lst.append
            total = 0
            for i in range(n):
                tbl1 = maketrans({"a": "x"})
                tbl2 = maketrans("ab", "cd")
                tbl3 = maketrans("ab", "cd", "e")
                total += len(tbl1) + len(tbl2) + len(tbl3)
                # Inline int & float args into direct METH_VALUE calls
                append(i)
                append(float(i) + 0.5)
                total += d.get(i % 3, 7)
                total += pow(i % 5, 2, 7)
                total += max(i % 4, 1, 2, 3)
                # Inline int & float receivers on method descriptors
                total += (i + 1).bit_length()
                total += len((i + 1).to_bytes(2, "big"))
                if not (float(i) + 0.5).is_integer():
                    total += 1
            return total, len(lst)

        expected = sum(
            1 + 2 + 3
            + ({1: 10, 2: 20}.get(i % 3, 7))
            + pow(i % 5, 2, 7)
            + max(i % 4, 1, 2, 3)
            + (i + 1).bit_length()
            + 2 + 1
            for i in range(WARMUP)
        )
        self.assertEqual(run_static_and_inline(WARMUP), (expected, 2 * WARMUP))

    def test_meth_value_reentrant_callback_and_exceptions_refcounts(self):
        class Tracked:
            def __init__(self, label):
                self.label = label
            def __str__(self):
                return f"<{self.label}>"

        # Re-entrant Python callback inside direct C calls (sorted key + custom __str__)
        # and caught/uncaught exceptions with strict refcount balance.
        refs = []
        def run_reentrant(n):
            out_len = 0
            errs = 0
            for i in range(n):
                t = Tracked(i)
                refs.append(weakref.ref(t))
                xs = [3, 1, 2]
                # METH_FASTCALL|METH_KEYWORDS with Python callback + METH_VALUE str.join
                sr = sorted(xs, key=lambda v: -v)
                out_len += len("-".join([str(t), str(sr[0])]))
                try:
                    # 3-arg METH_VALUE descriptor raising TypeError on bad arg
                    "abc".replace("a", t, 1)
                except TypeError:
                    errs += 1
                try:
                    # 4-arg METH_VALUE builtin raising TypeError on incomparable arg
                    max(1, 2, 3, t)
                except TypeError:
                    errs += 1
            return out_len, errs

        out_len, errs = run_reentrant(WARMUP)
        self.assertEqual(errs, 2 * WARMUP)
        self.assertGreater(out_len, 0)
        gc.collect()
        self.assertEqual(sum(1 for r in refs if r() is not None), 0)

    def test_method_jit_direct_c_calls(self):
        # Verify direct C-call lowering under Method JIT (PYTHON_TRACE=off) across
        # METH_NOARGS, METH_O, METH_VALUE (0..4 args + >4 fallback + METH_STATIC),
        # METH_FASTCALL fallback, re-entrant Python callbacks, exceptions, and refcounts.
        code = """
import collections, gc, math, weakref

class Tracked:
    def __init__(self, v):
        self.v = v
    def __str__(self):
        return f"T({self.v})"

def exercise(n):
    d = collections.deque()
    append = d.append
    copy_fn = d.copy
    maketrans = str.maketrans
    refs = []
    errs = 0
    total = 0
    for i in range(n):
        t = Tracked(i)
        refs.append(weakref.ref(t))
        append(t)
        d.pop()
        total += len(copy_fn())
        total += len("ab".upper())
        total += len("a-b-c".replace("-", "+", 1))
        total += len(maketrans("ab", "cd"))
        total += int(math.fma(float(i % 5), 2.0, 1.0))
        total += max(1, 2, 3, i % 7) + max(1, 2, 3, 4, i % 7)
        total += (i + 1).bit_length()
        total += sorted([3, 1, 2], key=lambda x: -x)[0]
        total += len(str(t))
        try:
            "abc".replace(t, "x")
        except TypeError:
            errs += 1
    return total, errs, refs

total, errs, refs = exercise(2000)
assert errs == 2000, errs
assert total > 0
gc.collect()
assert sum(1 for r in refs if r() is not None) == 0
"""
        script_helper.assert_python_ok(
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off",
        )

    def test_trace_ir_eliminates_c_call_guard_wrappers(self):
        code = """
import collections

def escape(s):
    return s.replace("&", "&amp;").replace("<", "&lt;")

def run(n):
    buf = collections.deque()
    write = buf.append
    for i in range(n):
        write("<td>")
        write(escape(str(i) + "<&"))
        write("</td>")
    return len(buf)

assert run(3000) == 9000
"""
        res = script_helper.assert_python_ok(
            "-X", "trace_dump=basic", "-X", "trace_filter=run", "-c", code,
            PYTHON_JIT="on", PYTHON_JIT_WARMUP="512", PYTHON_TRACE="on",
        )
        out = (res.out + res.err).decode("utf-8", errors="replace")
        self.assertIn("pytrace-trace 1", out)
        self.assertNotIn("call.IsDescriptorFastKeywords", out)
        self.assertNotIn("call.IsBuiltinFast", out)
        self.assertNotIn("frame.RecursionClear", out)
        self.assertIn("core.CStackOk", out)
        # Bound deque.append is inlined via shared intrinsic (0 call.CValue1),
        # while non-intrinsic str.replace keeps direct METH_VALUE C-call lowering
        self.assertNotIn("call.CValue1", out)
        self.assertIn("call.CValue2", out)
        self.assertNotIn("call.BuiltinValues", out)
        self.assertNotIn("call.DescriptorValues", out)
        # Constant/invariant MethodDef.flags & MethodDef.meth are folded/hoisted out of the loop body
        self.assertIn("trace.Loop", out)
        loop_body = out.split("trace.Loop", 1)[1]
        self.assertNotIn("MethodDef.flags", loop_body)
        self.assertNotIn("MethodDef.meth", loop_body)

    def test_method_ir_inlines_c_call_predicates(self):
        code = """
def escape(s):
    return s.replace("&", "&amp;")

def measure(seq, x, cls=list):
    return len(seq), str(x), cls(seq), max(1, 2, 3)

class MyStr(str):
    pass

for i in range(3000):
    assert escape("a&b") == "a&amp;b"
    assert measure("ab", i, list) == (2, str(i), ["a", "b"], 3)

# Subtype receiver must miss the exact d_type fast guard cleanly.
assert escape(MyStr("x&y")) == "x&amp;y"
assert (42).bit_length() == 6
assert (1.5).is_integer() is False
"""
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir", "-c", code,
            PYTHON_JIT="on", PYTHON_JIT_WARMUP="512", PYTHON_TRACE="off",
        )
        out = (res.out + res.err).decode("utf-8", errors="replace")
        self.assertIn("[method-jit] escape ", out)
        self.assertIn("[method-jit] measure ", out)
        # Monomorphic str.replace in escape() bakes its MethodDescr feedback
        # and folds MethodDescr.method / MethodDef.meth to compile-time consts.
        escape_ir = out.split("[method-jit] escape ", 1)[1].split("[method-jit] ", 1)[0]
        self.assertNotIn("MethodDescr.method", escape_ir)
        self.assertNotIn("MethodDef.meth", escape_ir)
        self.assertIn("call.CValue2", escape_ir)
        self.assertIn("call.CValue3", out)
        self.assertIn("CFunction.ml", out)
        self.assertIn("Type.vectorcall", out)
        self.assertIn("core.CStackOk", out)
        self.assertNotIn("call.IsDescriptor", out)
        self.assertNotIn("call.IsBuiltin", out)
        self.assertNotIn("call.CalleeIs", out)
        self.assertNotIn("frame.RecursionClear", out)

    def test_trace_inlines_deque_append(self):
        code = """
import collections

def fill_deque(d, n):
    for i in range(n):
        d.append(i)
    return len(d)

def fill_deque_objs(d, n):
    for i in range(n):
        d.append([i])
    return len(d)

# Normal unbounded append spanning multiple 64-element deque blocks
d = collections.deque()
assert fill_deque(d, 3000) == 3000
assert d[0] == 0 and d[63] == 63 and d[64] == 64 and d[-1] == 2999

# Counted heap objects (refcount integrity across inline mem.Store64)
do = collections.deque()
assert fill_deque_objs(do, 3000) == 3000
assert do[0] == [0] and do[64] == [64] and do[-1] == [2999]

# Bounded deque (maxlen eviction must exit guard cleanly)
db = collections.deque(maxlen=5)
assert fill_deque(db, 3000) == 5
assert list(db) == [2995, 2996, 2997, 2998, 2999]

# Subclass guard (both inheriting and overriding append)
class SubDeque(collections.deque):
    pass

class OverrideDeque(collections.deque):
    def __init__(self):
        super().__init__()
        self.calls = 0
    def append(self, x):
        self.calls += 1
        super().append(x)

ds = SubDeque()
assert fill_deque(ds, 200) == 200
assert ds[0] == 0 and ds[-1] == 199

dov = OverrideDeque()
assert fill_deque(dov, 200) == 200
assert dov.calls == 200 and dov[-1] == 199
"""
        res = script_helper.assert_python_ok(
            "-X", "trace_dump=basic", "-X", "trace_filter=fill_deque", "-c", code,
            PYTHON_JIT="on", PYTHON_JIT_WARMUP="512", PYTHON_TRACE="on",
        )
        out = (res.out + res.err).decode("utf-8", errors="replace")
        self.assertIn("pytrace-trace 1", out)
        self.assertIn("trace.Loop", out)
        # First trace (fill_deque on unbounded deque) must inline deque.append
        # via shared mem.Store32/mem.Store64 without opaque call.CValue1.
        first_trace = out.split("pytrace-trace 1", 1)[1].split("pytrace-trace 1", 1)[0]
        self.assertIn("trace.Loop", first_trace)
        loop_body = first_trace.split("trace.Loop", 1)[1]
        self.assertNotIn("call.CValue1", loop_body)
        self.assertIn("mem.Store32", loop_body)
        self.assertIn("mem.Store64", loop_body)

    def test_trace_inlines_list_pop(self):
        code = """
import gc, weakref

class Tracked:
    pass

def drain_list(n):
    total = 0
    for i in range(n):
        xs = [i, i + 1, i + 2, i + 3]
        total += xs.pop()
        total += xs.pop()
    return total

assert drain_list(3000) == sum((i + 3) + (i + 2) for i in range(3000))

# Shrink trigger (allocated > 32 dropping below half must fall back cleanly)
def pop_until_empty(xs):
    acc = 0
    while xs:
        acc += xs.pop()
    return acc

big = list(range(200))
assert pop_until_empty(big) == sum(range(200))
assert big == []

# Empty list must raise IndexError cleanly
def pop_once(xs):
    return xs.pop()

for _ in range(2500):
    assert pop_once([1]) == 1
try:
    pop_once([])
    raise AssertionError("expected IndexError")
except IndexError:
    pass

# Counted objects: ownership transfer from ob_item[n-1] must preserve refcounts
refs = []
def pop_objs(n):
    for _ in range(n):
        t = Tracked()
        refs.append(weakref.ref(t))
        xs = [t, t]
        a = xs.pop()
        b = xs.pop()
        assert a is t and b is t

pop_objs(2500)
gc.collect()
assert sum(1 for r in refs if r() is not None) == 0

# Subclasses (inheriting and overriding pop)
class SubList(list):
    pass

class OverrideList(list):
    def __init__(self, items):
        super().__init__(items)
        self.calls = 0
    def pop(self):
        self.calls += 1
        return super().pop()

def pop_from_all(seq):
    acc = 0
    for xs in seq:
        acc += xs.pop()
    return acc

sl = SubList([10, 20])
ol = OverrideList([30, 40])
mixed = [[1, 2] for _ in range(2500)] + [sl, ol]
assert pop_from_all(mixed) == 2500 * 2 + 20 + 40
assert ol.calls == 1 and sl == [10] and ol == [30]
"""
        res = script_helper.assert_python_ok(
            "-X", "trace_dump=basic", "-X", "trace_filter=drain_list", "-c", code,
            PYTHON_JIT="on", PYTHON_JIT_WARMUP="512", PYTHON_TRACE="on",
        )
        out = (res.out + res.err).decode("utf-8", errors="replace")
        self.assertIn("pytrace-trace 1", out)
        first_trace = out.split("pytrace-trace 1", 1)[1].split("pytrace-trace 1", 1)[0]
        self.assertIn("trace.Loop", first_trace)
        loop_body = first_trace.split("trace.Loop", 1)[1]
        self.assertNotIn("call.CValue0", loop_body)
        self.assertIn("List.size", loop_body)
        self.assertIn("mem.Load64", loop_body)

    def test_trace_inlines_dict_get(self):
        code = """
import gc, weakref

class Tracked:
    pass

def sum_str_dict(d, keys):
    total = 0
    for k in keys:
        total += d.get(k)
        total += d.get(k, 0)
    return total

d_small = {"alpha": 1, "beta": 2, "gamma": 3}
assert sum_str_dict(d_small, ["alpha", "beta", "gamma"] * 1000) == 12000

# Large dict (>128 slots, 2-byte dk_indices)
d_wide = {f"k{i}": i for i in range(250)}
wide_keys = list(d_wide.keys()) * 12
assert sum_str_dict(d_wide, wide_keys) == 2 * 12 * sum(range(250))

# Inline int keys (DICT_KEYS_GENERAL, both 1B and 2B indices)
def sum_int_dict(d, n):
    total = 0
    for i in range(n):
        total += d.get(i % 200, -1)
    return total

d_int = {i: i * 3 for i in range(200)}
assert sum_int_dict(d_int, 3000) == sum((i % 200) * 3 for i in range(3000))

# Missing key, custom default (including counted object), non-interned str,
# uncached-hash str, non-ASCII str, split-table instance __dict__, subclasses.
class Holder:
    def __init__(self, a, b):
        self.a = a
        self.b = b

class SubDict(dict):
    pass

class OverrideDict(dict):
    def get(self, k, default=None):
        return ("override", super().get(k, default))

refs = []
def exercise_edges(d, keys):
    out = []
    for k in keys:
        t = Tracked()
        refs.append(weakref.ref(t))
        v1 = d.get(k)
        v2 = d.get(k, t)
        out.append((v1, v2 is t))
    return out

h = Holder(11, 22)
non_interned = "".join(["al", "pha"])
non_ascii = "caf\u00e9"
d_edge = {"alpha": 7, non_ascii: 9}
edge_keys = ["alpha"] * 2500 + [non_interned, "missing", non_ascii, 123]
res = exercise_edges(d_edge, edge_keys)
assert res[0] == (7, False)
assert res[-4] == (7, False)
assert res[-3] == (None, True)
assert res[-2] == (9, False)
assert res[-1] == (None, True)
del res
gc.collect()
assert sum(1 for r in refs if r() is not None) == 0

assert sum_str_dict(h.__dict__, ["a", "b"] * 100) == 2 * 100 * (11 + 22)
sd = SubDict({"alpha": 5})
assert sum_str_dict(sd, ["alpha"] * 100) == 1000
od = OverrideDict({"alpha": 5})
assert od.get("alpha") == ("override", 5)
"""
        res = script_helper.assert_python_ok(
            "-X", "trace_dump=basic", "-X", "trace_filter=sum_str_dict", "-c", code,
            PYTHON_JIT="on", PYTHON_JIT_WARMUP="512", PYTHON_TRACE="on",
        )
        out = (res.out + res.err).decode("utf-8", errors="replace")
        self.assertIn("pytrace-trace 1", out)
        first_trace = out.split("pytrace-trace 1", 1)[1].split("pytrace-trace 1", 1)[0]
        self.assertIn("trace.Loop", first_trace)
        loop_body = first_trace.split("trace.Loop", 1)[1]
        self.assertNotIn("call.CValue1", loop_body)
        self.assertNotIn("call.CValue2", loop_body)
        # Dict.keys is hoisted out of the loop body into the pre-loop prologue
        self.assertIn("Dict.keys", first_trace)
        self.assertNotIn("Dict.keys", loop_body)
        self.assertIn("mem.Load32", loop_body)

    def test_trace_inlines_str_startswith_endswith(self):
        code = """
def count_affixes(items):
    total = 0
    for s in items:
        if s.startswith("SELECT "):
            total += 1
        if s.endswith(".py"):
            total += 2
        if s.startswith("_"):
            total += 4
        if s.endswith("application/json"):
            total += 8
    return total

data = [
    "SELECT * FROM t.py",
    "_internal_application/json",
    "plain_string_value",
    "foo.py",
] * 750
expected = 750 * ((1 + 2) + (4 + 8) + 0 + 2)
assert count_affixes(data) == expected

# Edge cases: empty string, empty pattern, short strings, lengths 1..16,
# dynamic 1-char and multi-char patterns, tuple of prefixes, non-ASCII, subclasses.
def check_edges(items, dyn1, dyn3):
    hits = 0
    for s in items:
        hits += int(s.startswith(""))
        hits += int(s.endswith(""))
        hits += int(s.startswith("a"))
        hits += int(s.endswith("z"))
        hits += int(s.startswith("ab"))
        hits += int(s.endswith("xyz"))
        hits += int(s.startswith("abcd"))
        hits += int(s.endswith("12345678"))
        hits += int(s.startswith(dyn1))
        hits += int(s.endswith(dyn1))
        hits += int(s.startswith(dyn3))
        hits += int(s.startswith(("a", "c")))
    return hits

class SubStr(str):
    pass

class OverrideStr(str):
    def startswith(self, prefix):
        return True
    def endswith(self, suffix):
        return True

edge_items = ["abcd12345678xyz"] * 2500 + [
    "",
    "a",
    "z",
    "caf\u00e9",
    "\U0001f600abc",
    SubStr("abcd12345678xyz"),
    OverrideStr("nope"),
]
# Verify exact parity with CPython builtins via direct oracle check
def oracle(items, dyn1, dyn3):
    hits = 0
    for s in items:
        for fn, arg in (
            (s.startswith, ""), (s.endswith, ""),
            (s.startswith, "a"), (s.endswith, "z"),
            (s.startswith, "ab"), (s.endswith, "xyz"),
            (s.startswith, "abcd"), (s.endswith, "12345678"),
            (s.startswith, dyn1), (s.endswith, dyn1),
            (s.startswith, dyn3), (s.startswith, ("a", "c")),
        ):
            hits += int(fn(arg))
    return hits

assert check_edges(edge_items, "a", "abc") == oracle(edge_items, "a", "abc")
"""
        res = script_helper.assert_python_ok(
            "-X", "trace_dump=basic", "-X", "trace_filter=count_affixes", "-c", code,
            PYTHON_JIT="on", PYTHON_JIT_WARMUP="512", PYTHON_TRACE="on",
        )
        out = (res.out + res.err).decode("utf-8", errors="replace")
        self.assertIn("pytrace-trace 1", out)
        first_trace = out.split("pytrace-trace 1", 1)[1].split("pytrace-trace 1", 1)[0]
        self.assertIn("trace.Loop", first_trace)
        loop_body = first_trace.split("trace.Loop", 1)[1]
        self.assertNotIn("call.CValue1", loop_body)
        self.assertIn("val.TruthObject", loop_body)

    def test_bound_cfunction_shared_intrinsics(self):
        # Bound PyCFunctionObject calls (Call.BuiltinFast / Call.BuiltinFastKeywords)
        # for deque.append, list.append, list.pop, dict.get, and str.startswith/endswith
        # share the exact same inline IR as unbound descriptors in both JIT-T and JIT-M,
        # while preserving subclass/maxlen/monkeypatch/refcount semantics.
        code = """
import collections
import gc
import weakref

def run_bound_deque(items):
    d = collections.deque()
    w = d.append
    for x in items:
        w(x)
    return len(d)

def run_bound_list(items):
    lst = []
    app = lst.append
    pop = lst.pop
    acc = 0
    for x in items:
        app(x)
        acc += pop()
    return acc

def run_bound_dict_and_str(keys, s):
    d = {"a": 10, "b": 20, "c": 30}
    get = d.get
    sw = s.startswith
    ew = s.endswith
    acc = 0
    for k in keys:
        v = get(k)
        if v is not None:
            acc += v
        acc += get(k, 5)
        if sw("pre"):
            acc += 1
        if ew("suf"):
            acc += 2
    return acc

items = list(range(2500))
assert run_bound_deque(items) == 2500
assert run_bound_list(items) == sum(items)
keys = ["a", "b", "missing", "c"] * 600
assert run_bound_dict_and_str(keys, "pre_mid_suf") == (10 + 20 + 30) * 600 + (10 + 20 + 5 + 30) * 600 + 3 * len(keys)

# Edge cases: maxlen deque, subclasses, monkeypatched callables, empty pop, attribute-stored bound method
class SubDeque(collections.deque):
    def append(self, x):
        super().append(x * 2)

class SubList(list):
    def append(self, x):
        super().append(x + 100)

class SubDict(dict):
    def get(self, k, default=None):
        return super().get(k, default)

class SubStr(str):
    def startswith(self, prefix):
        return False

class Holder:
    def __init__(self, w):
        self.w = w

def call_writer(fns, n):
    out = []
    for i in range(n):
        fn = fns[i % len(fns)]
        fn(i)
    return out

dq_plain = collections.deque()
dq_max = collections.deque(maxlen=4)
dq_sub = SubDeque()
lst_plain = []
lst_sub = SubList()
patched = []
call_writer([dq_plain.append] * 300 + [dq_max.append, dq_sub.append, lst_plain.append, lst_sub.append, lambda x: patched.append(x)], 310)
assert len(dq_max) <= 4
assert len(dq_sub) >= 1 and dq_sub[0] % 2 == 0
assert len(lst_sub) >= 1 and lst_sub[0] >= 100
assert len(patched) >= 1

# Bound method stored on instance attribute (Mako-style __M_writer)
dq_attr = collections.deque()
h = Holder(dq_attr.append)
for i in range(1500):
    h.w(i)
assert len(dq_attr) == 1500 and dq_attr[-1] == 1499

# Empty list.pop raises IndexError
empty_pop = [].pop
try:
    empty_pop()
    assert False
except IndexError:
    pass

# dict.get subclass + non-str key + str.startswith subclass/tuple
sd = SubDict(a=1)
assert sd.get("a") == 1 and sd.get("z", 9) == 9
d_int = {1: 42}
dg = d_int.get
assert sum(dg(1, 0) for _ in range(1200)) == 42 * 1200
ss = SubStr("pre_suf")
assert ss.startswith("pre") is False
sw_fn = "prefix".startswith
assert sw_fn(("x", "pre")) is True

# Refcount / weakref balance across bound deque.append and list.append
class Tracked:
    pass

refs = []
dq_rc = collections.deque()
dq_w = dq_rc.append
lst_rc = []
lst_w = lst_rc.append
lst_p = lst_rc.pop
for _ in range(1500):
    t = Tracked()
    refs.append(weakref.ref(t))
    dq_w(t)
    lst_w(t)
    dq_rc.pop()
    lst_p()
del t
gc.collect()
assert sum(1 for r in refs if r() is not None) == 0
"""
        for trace in ("on", "off"):
            with self.subTest(trace=trace):
                args = ["-c", code]
                if trace == "on":
                    args = ["-X", "trace_dump=basic", "-X", "trace_filter=run_bound_deque", "-c", code]
                res = script_helper.assert_python_ok(
                    *args, PYTHON_JIT="on", PYTHON_JIT_WARMUP="512", PYTHON_TRACE=trace,
                )
                if trace == "on":
                    out = (res.out + res.err).decode("utf-8", errors="replace")
                    self.assertIn("pytrace-trace 1", out)
                    first_trace = out.split("pytrace-trace 1", 1)[1].split("pytrace-trace 1", 1)[0]
                    self.assertIn("trace.Loop", first_trace)
                    loop_body = first_trace.split("trace.Loop", 1)[1]
                    self.assertNotIn("call.CValue1", loop_body)


if __name__ == "__main__":
    unittest.main()

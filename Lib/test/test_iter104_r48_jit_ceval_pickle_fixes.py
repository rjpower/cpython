"""Regression tests for Iter 104 Track 104A (Round-48 JIT/ceval/getargs/pickle fixes)."""

import gc
import operator
import os
import pickle
import pickletools
import platform
import subprocess
import sys
import types
import unittest
from functools import partial
from test.support import import_helper


class _PickleItem:
    pass


class _GCAppendTarget:
    def __init__(self):
        self.items = []

    def append(self, x):
        gc.collect()
        self.items.append(x)


class _GCAppendFailTarget:
    def __init__(self):
        self.count = 0

    def append(self, x):
        self.count += 1
        gc.collect()
        if self.count == 3:
            raise RuntimeError("boom in append")


class _ReduceToAppend:
    def __init__(self, target_cls, n=10):
        self.target_cls = target_cls
        self.n = n

    def __reduce__(self):
        return self.target_cls, (), None, iter([_PickleItem() for _ in range(self.n)])


class _GCAddTarget:
    def __init__(self):
        self.items = []

    def add(self, x):
        gc.collect()
        self.items.append(x)


class _GCAddFailTarget:
    def __init__(self):
        self.count = 0

    def add(self, x):
        self.count += 1
        gc.collect()
        if self.count == 3:
            raise RuntimeError("boom in add")


class _PopGCItem:
    def __del__(self):
        gc.collect()


class PicklePdataGCTraverseTests(unittest.TestCase):
    """R48-O01: Pdata_traverse must never visit stolen/closing stack slots."""

    def test_do_append_custom_gc_collect(self):
        for proto in (2, 3, 4, 5):
            data = pickle.dumps(_ReduceToAppend(_GCAppendTarget, 12), protocol=proto)
            obj = pickle.loads(data)
            self.assertIsInstance(obj, _GCAppendTarget)
            self.assertEqual(len(obj.items), 12)

    def test_do_append_custom_gc_collect_with_error(self):
        for proto in (2, 4, 5):
            data = pickle.dumps(_ReduceToAppend(_GCAppendFailTarget, 8), protocol=proto)
            with self.assertRaisesRegex(RuntimeError, "boom in append"):
                pickle.loads(data)

    def test_load_additems_custom_gc_collect(self):
        # Build a protocol-4 pickle stream that creates a custom target with
        # add() and feeds it items via MARK ... ADDITEMS.
        stream = bytearray()
        stream += b"\x80\x04"  # PROTO 4
        # Push _GCAddTarget()
        mod = __name__.encode("utf-8")
        cls_name = b"_GCAddTarget"
        stream += b"\x8c" + bytes([len(mod)]) + mod
        stream += b"\x8c" + bytes([len(cls_name)]) + cls_name
        stream += b"\x93"  # STACK_GLOBAL
        stream += b")"     # EMPTY_TUPLE
        stream += b"R"     # REDUCE -> _GCAddTarget()
        stream += b"("     # MARK
        item_name = b"_PickleItem"
        for _ in range(8):
            stream += b"\x8c" + bytes([len(mod)]) + mod
            stream += b"\x8c" + bytes([len(item_name)]) + item_name
            stream += b"\x93)R"
        stream += b"\x90"  # ADDITEMS
        stream += b"."     # STOP

        obj = pickle.loads(bytes(stream))
        self.assertIsInstance(obj, _GCAddTarget)
        self.assertEqual(len(obj.items), 8)

    def test_load_additems_custom_gc_collect_with_error(self):
        stream = bytearray()
        stream += b"\x80\x04"
        mod = __name__.encode("utf-8")
        cls_name = b"_GCAddFailTarget"
        stream += b"\x8c" + bytes([len(mod)]) + mod
        stream += b"\x8c" + bytes([len(cls_name)]) + cls_name
        stream += b"\x93)R("
        item_name = b"_PickleItem"
        for _ in range(6):
            stream += b"\x8c" + bytes([len(mod)]) + mod
            stream += b"\x8c" + bytes([len(item_name)]) + item_name
            stream += b"\x93)R"
        stream += b"\x90."

        with self.assertRaisesRegex(RuntimeError, "boom in add"):
            pickle.loads(bytes(stream))

    def test_load_pop_finalizer_gc_collect(self):
        # POP on an object whose __del__ triggers gc.collect() must detach
        # the Pdata slot before closing it.
        stream = bytearray()
        stream += b"\x80\x04"
        mod = __name__.encode("utf-8")
        item_name = b"_PopGCItem"
        stream += b"N"  # None (final return value)
        for _ in range(5):
            stream += b"\x8c" + bytes([len(mod)]) + mod
            stream += b"\x8c" + bytes([len(item_name)]) + item_name
            stream += b"\x93)R"
            stream += b"0"  # POP
        stream += b"."

        self.assertIsNone(pickle.loads(bytes(stream)))

    def test_exact_list_appends_under_aggressive_gc(self):
        old = gc.get_threshold()
        try:
            gc.set_threshold(1, 1, 1)
            payload = [_PickleItem() for _ in range(50)]
            data = pickle.dumps(payload, protocol=4)
            loaded = pickle.loads(data)
            self.assertEqual(len(loaded), 50)
        finally:
            gc.set_threshold(*old)


class MethodJitNestedTplBudgetTests(unittest.TestCase):
    """R48-O03: Cumulative MJ_EBB_MAX_TPL budget for nested inlining."""

    def test_nested_getitem_40_locals_getframe(self):
        pad = "; ".join(f"v{k} = i" for k in range(40))
        ns = {"sys": sys}
        exec(
            f"""
class C:
    def __getitem__(self, i):
        {pad}
        if i == 1900:
            sys._getframe()
        return v39

def inner(c, i):
    {pad}
    return c[i] + v0

def hot(c, n):
    s = 0
    for i in range(n):
        s += inner(c, i)
    return s
""",
            ns,
        )
        hot, c = ns["hot"], ns["C"]()
        for _ in range(10):
            self.assertEqual(hot(c, 2000), 3998000)

    def test_nested_function_and_init_high_slot_counts(self):
        pad = "; ".join(f"v{k} = i" for k in range(36))
        ns = {"sys": sys}
        exec(
            f"""
class Box:
    def __init__(self, i):
        {pad}
        self.x = v35

def leaf(i):
    {pad}
    if i == 500:
        sys._getframe()
    return v35 + v0

def mid(i):
    {pad}
    return leaf(i) + Box(i).x + v1

def driver(n):
    total = 0
    for i in range(n):
        total += mid(i)
    return total
""",
            ns,
        )
        driver = ns["driver"]
        for _ in range(6):
            self.assertEqual(driver(600), 4 * sum(range(600)))

    def test_mode0_branching_high_slot_count(self):
        pad = "; ".join(f"v{k} = i + {k}" for k in range(56))
        ns = {}
        exec(
            f"""
def wide_branch(i):
    {pad}
    if i & 1:
        return v55
    return v0

def caller(n):
    s = 0
    for i in range(n):
        s += wide_branch(i)
    return s
""",
            ns,
        )
        caller = ns["caller"]
        expected = sum((i + 55) if (i & 1) else i for i in range(400))
        for _ in range(6):
            self.assertEqual(caller(400), expected)


class ThpDiscardFailurePreservesLiveCodeTests(unittest.TestCase):
    """R48-O04: chunk_reback_as_thp must restore live pages if DiscardPages fails."""

    @unittest.skipUnless(
        sys.platform == "linux" and platform.machine() == "x86_64",
        "x86_64 Linux seccomp + mlock test",
    )
    def test_discard_failure_does_not_zero_live_jit_code(self):
        script = r"""
import ctypes
import re
import struct
import sys

libc = ctypes.CDLL(None, use_errno=True)

# Return EINVAL for MADV_DONTNEED_LOCKED (24) to simulate glibc < 2.36 / Linux < 5.18.
insns = [
    (0x20, 0, 0, 0),
    (0x15, 0, 3, 28),               # SYS_madvise (x86_64)
    (0x20, 0, 0, 32),               # args[2] = advice
    (0x15, 0, 1, 24),               # MADV_DONTNEED_LOCKED
    (0x06, 0, 0, 0x00050000 | 22),  # SECCOMP_RET_ERRNO | EINVAL
    (0x06, 0, 0, 0x7FFF0000),       # SECCOMP_RET_ALLOW
]
bpf = b"".join(struct.pack("HBBI", *i) for i in insns)
arr = ctypes.create_string_buffer(bpf)

class SockFprog(ctypes.Structure):
    _fields_ = [("len", ctypes.c_ushort), ("filter", ctypes.c_void_p)]

prog = SockFprog(len(insns), ctypes.addressof(arr))
if libc.prctl(38, 1, 0, 0, 0) != 0 or libc.prctl(22, 2, ctypes.byref(prog), 0, 0) != 0:
    print("SKIP:seccomp")
    sys.exit(0)

PAGE, CHUNK = 4096, 2 << 20

def make(i, branches=160):
    ns = {}
    lines = ["  for k in range(n):"]
    for j in range(branches):
        lines.append(f"    if (x + {j}) & 1: x = (x + {j + i}) & 0x3fffffff")
    exec("def f(x, n=2):\n" + "\n".join(lines) + "\n  return x", ns)
    return ns["f"]

def warm(f):
    r = 0
    for k in range(180):
        r = f(k, 2)
    return r

funcs = []
want = []
locked_lo = None
for i in range(135):
    f = make(i, 160)
    w = warm(f)
    funcs.append(f)
    want.append(w)
    if locked_lo is None:
        with open("/proc/self/maps") as fp:
            for line in fp:
                m = re.match(r"([0-9a-f]+)-([0-9a-f]+) r-xp \S+ \S+ 0\s*$", line)
                if m:
                    lo, hi = (int(g, 16) for g in m.groups())
                    if lo % CHUNK == 0 and 4 * PAGE <= hi - lo < 64 * PAGE:
                        rc = libc.mlock(ctypes.c_void_p(hi - PAGE), ctypes.c_size_t(PAGE))
                        if rc != 0:
                            print("SKIP:mlock")
                            sys.exit(0)
                        locked_lo = lo
                        break
    elif i % 8 == 0:
        # Stop once the locked chunk has been rebacked into a 2 MiB VMA.
        promoted = False
        with open("/proc/self/maps") as fp:
            for line in fp:
                m = re.match(r"([0-9a-f]+)-([0-9a-f]+) r-xp \S+ \S+ 0\s*$", line)
                if m:
                    lo, hi = (int(g, 16) for g in m.groups())
                    if lo == locked_lo and hi - lo >= CHUNK:
                        promoted = True
                        break
        if promoted:
            break

for fn, exp in zip(funcs[:20], want[:20]):
    assert warm(fn) == exp
print("OK")
"""
        proc = subprocess.run(
            [sys.executable, "-c", script],
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(
            proc.returncode,
            0,
            f"subprocess failed (rc={proc.returncode}): stdout={proc.stdout!r} stderr={proc.stderr!r}",
        )
        if proc.stdout.strip().startswith("SKIP:"):
            self.skipTest(proc.stdout.strip())
        self.assertEqual(proc.stdout.strip(), "OK")


class ParseArrayAndKeywordsNonStrKwnamesTests(unittest.TestCase):
    """R48-N01: PyArg_ParseArrayAndKeywords must reject non-str/inline kwnames cleanly."""

    def test_nonstr_and_inline_kwnames(self):
        _testcapi = import_helper.import_module("_testcapi")
        fn = _testcapi.pyarg_parsearrayandkeywords

        # Inline values and heap non-str keys via partial and methodcaller.
        bad_keys = [1, 1.5, None, True, object(), 1 << 62]
        for key in bad_keys:
            with self.subTest(caller="partial", key=key):
                with self.assertRaisesRegex(TypeError, "keywords must be strings"):
                    partial(fn, 1, 2, **{key: 3})()
            with self.subTest(caller="methodcaller", key=key):
                with self.assertRaisesRegex(TypeError, "keywords must be strings"):
                    operator.methodcaller("pyarg_parsearrayandkeywords", 1, 2, **{key: 3})(_testcapi)

        # Mixed valid keyword + non-str keyword.
        for key in (1, object()):
            with self.subTest(mixed_key=key):
                with self.assertRaisesRegex(TypeError, "keywords must be strings"):
                    partial(fn, 1, **{"b": 2, key: 3})()
                with self.assertRaisesRegex(TypeError, "keywords must be strings"):
                    partial(fn, 1, **{key: 3, "b": 2})()

        # Positional overflow is reported before keyword scanning (matches upstream).
        with self.assertRaisesRegex(TypeError, "takes at most 3 arguments"):
            partial(fn, 1, 2, 3, **{1: 2})()

        # Valid calls still work via partial and methodcaller.
        self.assertEqual(partial(fn, 1, 2, c=3)(), (1, 2, 3))
        self.assertEqual(
            operator.methodcaller("pyarg_parsearrayandkeywords", 1, b=2, c=3)(_testcapi),
            (1, 2, 3),
        )


class MatchClassNonStrKwargTests(unittest.TestCase):
    """R48-N02: _PyEval_MatchClass must reject inline/non-str keyword names cleanly."""

    def _replace_match_kw_tuple(self, func, replacement):
        c = func.__code__
        nc = tuple(replacement if x == ("a",) else x for x in c.co_consts)
        return types.FunctionType(
            c.replace(co_consts=nc),
            func.__globals__,
            closure=func.__closure__,
        )

    def test_inline_and_heap_nonstr_kwarg_names(self):
        def f(x):
            match x:
                case object(a=1):
                    return True
            return False

        cases = [
            (1, "int"),
            (1.5, "float"),
            (None, "NoneType"),
            (True, "bool"),
            (1 << 62, "int"),
            (object(), "object"),
            ([], "list"),
        ]
        for bad_name, tp_name in cases:
            g = self._replace_match_kw_tuple(f, (bad_name,))
            with self.subTest(bad_name=bad_name):
                with self.assertRaisesRegex(
                    TypeError,
                    f"attribute name must be string, not '{tp_name}'",
                ):
                    g(object())

    def test_nonstr_kwarg_with_positional_pattern_seen_set(self):
        class Point:
            __match_args__ = ("x",)

            def __init__(self, x, a):
                self.x = x
                self.a = a

        def f(p):
            match p:
                case Point(1, a=2):
                    return True
            return False

        for bad_name, tp_name in [(1, "int"), (1.5, "float"), (object(), "object"), ([], "list")]:
            g = self._replace_match_kw_tuple(f, (bad_name,))
            with self.subTest(bad_name=bad_name):
                with self.assertRaisesRegex(
                    TypeError,
                    f"attribute name must be string, not '{tp_name}'",
                ):
                    g(Point(1, 2))

    def test_str_subclass_kwarg_name_matches(self):
        class MyStr(str):
            pass

        class Obj:
            a = 42

        def f(x):
            match x:
                case Obj(a=v):
                    return v
            return None

        g = self._replace_match_kw_tuple(f, (MyStr("a"),))
        self.assertEqual(g(Obj()), 42)


if __name__ == "__main__":
    unittest.main()

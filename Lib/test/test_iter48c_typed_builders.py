"""Tests for Track 48C (Iter 48): Method-JIT adoption of the 448 generated
_PyJitB_* typed builders via mj_emit_node / jit_sink_node, JitTplSlot zero-cost
newtype compile-time safety, and consumer-scoped op-legality enforcement in
JitRewriteSink / _PyJitSimplify_ValidateRewrite.
"""

import array
import ctypes
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from test import test_tools
from test.support import import_helper

capi = import_helper.import_module("_testinternalcapi")
HAS_JIT = (
    hasattr(capi, "jit_memory_info")
    and capi.jit_memory_info() is not None
)

ROOT = Path(test_tools.basepath)
GEN_OPS_H = ROOT / "Python" / "jit" / "generated" / "generated_jit_ops.h"
INTERNAL_H = ROOT / "Python" / "jit" / "method" / "internal.h"
SINK_H = ROOT / "Python" / "jit" / "method" / "lower" / "sink.h"
LOWER_H = ROOT / "Python" / "jit" / "method" / "lower" / "lower.h"
LOWER_DIR = ROOT / "Python" / "jit" / "method" / "lower"
EBB_C = ROOT / "Python" / "jit" / "method" / "ebb.c"

# Constants mirroring Python/jit/ir/api/jit_ir.h, jit_simplify.h, generated_jit_ops.h
_PyJIT_NO_REF = 0xFFFF
_PyJIT_REWRITE_TEMP0 = _PyJIT_NO_REF - 1
_PyJIT_REWRITE_IMM = _PyJIT_NO_REF - 2

_PyJIT_REWRITE_NONE = 0
_PyJIT_REWRITE_REF = 1
_PyJIT_REWRITE_CONST = 2
_PyJIT_REWRITE_OPS = 3

_PyJIT_REP_I64 = 1

_PyJIT_MODE_METHOD = 1 << 0
_PyJIT_MODE_TRACE = 1 << 1
_PyJIT_MODE_KERNEL = 1 << 2

_PyJIT_STAGE_EXPANDED = 1 << 0
_PyJIT_STAGE_OPTIMIZED = 1 << 1
_PyJIT_STAGE_CODEGEN = 1 << 2


class _PyJitIns(ctypes.Structure):
    _fields_ = [
        ("op", ctypes.c_uint16),
        ("rep", ctypes.c_uint8),
        ("own", ctypes.c_uint8),
        ("nargs", ctypes.c_uint8),
        ("snap", ctypes.c_uint16),
        ("args", ctypes.c_uint32),
        ("keeper", ctypes.c_uint16),
        ("field", ctypes.c_uint16),
        ("imm", ctypes.c_int64),
    ]


class _PyJitRewriteOp(ctypes.Structure):
    _fields_ = [
        ("op", ctypes.c_uint16),
        ("rep", ctypes.c_uint8),
        ("nargs", ctypes.c_uint8),
        ("args", ctypes.c_uint16 * 2),
        ("const_rep", ctypes.c_uint8 * 2),
        ("const_val", ctypes.c_int64 * 2),
    ]


class _PyJitRewrite(ctypes.Structure):
    _fields_ = [
        ("kind", ctypes.c_uint8),
        ("rep", ctypes.c_uint8),
        ("nops", ctypes.c_uint8),
        ("ref", ctypes.c_uint16),
        ("imm", ctypes.c_int64),
        ("ops", _PyJitRewriteOp * 2),
    ]


_CONST_CB = ctypes.CFUNCTYPE(ctypes.c_uint16, ctypes.c_void_p, ctypes.c_uint8, ctypes.c_int64)
_EMIT_CB = ctypes.CFUNCTYPE(
    ctypes.c_uint16, ctypes.c_void_p, ctypes.POINTER(_PyJitIns), ctypes.POINTER(ctypes.c_uint16)
)
_REPLACE_REF_CB = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_void_p, ctypes.c_uint16, ctypes.POINTER(ctypes.c_uint16)
)
_CAN_APPLY_CB = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(_PyJitRewrite), ctypes.c_uint32
)
_CHECKPOINT_CB = ctypes.CFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p)
_ROLLBACK_CB = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint32)


class JitRewriteSink(ctypes.Structure):
    _fields_ = [
        ("ctx", ctypes.c_void_p),
        ("constant", _CONST_CB),
        ("emit", _EMIT_CB),
        ("replace_ref", _REPLACE_REF_CB),
        ("can_apply", _CAN_APPLY_CB),
        ("checkpoint", _CHECKPOINT_CB),
        ("rollback", _ROLLBACK_CB),
        ("ref_map", ctypes.POINTER(ctypes.c_uint16)),
        ("ref_limit", ctypes.c_uint32),
        ("max_ops", ctypes.c_uint8),
        ("flags", ctypes.c_uint8),
        ("allowed_mode", ctypes.c_uint8),
        ("allowed_stage", ctypes.c_uint8),
    ]


class _LegacyJitRewriteSink(ctypes.Structure):
    _fields_ = JitRewriteSink._fields_[:-2]


def _load_rewrite_api():
    try:
        validate = ctypes.pythonapi._PyJitSimplify_ValidateRewrite
        apply_rw = ctypes.pythonapi._PyJitSimplify_ApplyRewrite
    except AttributeError:
        return None, None
    validate.argtypes = [
        ctypes.POINTER(_PyJitRewrite),
        ctypes.POINTER(JitRewriteSink),
        ctypes.POINTER(ctypes.c_uint32),
    ]
    validate.restype = ctypes.c_int
    apply_rw.argtypes = [
        ctypes.POINTER(_PyJitRewrite),
        ctypes.POINTER(JitRewriteSink),
        ctypes.POINTER(ctypes.c_uint16),
    ]
    apply_rw.restype = ctypes.c_int
    return validate, apply_rw


_VALIDATE_FN, _APPLY_FN = _load_rewrite_api()


def _parse_op_ids():
    text = GEN_OPS_H.read_text()
    m = re.search(r"typedef enum \{(.*?)\} _PyJitOpId;", text, re.DOTALL)
    assert m is not None
    ops = {}
    cur = 0
    for line in m.group(1).splitlines():
        line = line.strip()
        if not line or line.startswith("//") or line.startswith("/*"):
            continue
        em = re.match(r"(_PyJIT_OP_\w+)\s*(?:=\s*(\d+))?\s*,?", line)
        if em:
            name = em.group(1)
            if em.group(2) is not None:
                cur = int(em.group(2))
            ops[name] = cur
            cur += 1
    return ops


class TestTypedBuildersAndTplSlotAdoption(unittest.TestCase):
    """Verify Method-JIT adoption of generated _PyJitB_* typed builders
    and JitTplSlot newtype across lower/ and ebb.c."""

    def test_adapters_and_newtype_defined_in_sink_h(self):
        if not SINK_H.exists() or not INTERNAL_H.exists():
            self.skipTest("source tree not available")
        internal_txt = INTERNAL_H.read_text()
        sink_txt = SINK_H.read_text()
        self.assertIn("typedef struct {\n    uint16_t idx;\n} JitTplSlot;", internal_txt)
        self.assertIn("static_assert(sizeof(JitTplSlot) == sizeof(uint16_t)", internal_txt)
        for sym in (
            "mj_emit_node(",
            "mj_emit_checked_node(",
            "jit_sink_node(",
            "jit_sink_checked_node(",
            "mj_load_tpl(",
            "mj_store_tpl(",
        ):
            self.assertIn(sym, sink_txt, f"Missing {sym} in sink.h")

        lower_txt = LOWER_H.read_text()
        self.assertIn("JitTplSlot meta_slot;", lower_txt)
        self.assertIn("JitTplSlot val_slot;", lower_txt)
        self.assertIn("JitTplSlot val_ptr_slot;", lower_txt)

    def test_method_lower_and_ebb_adopt_typed_builders_and_tpl_slot(self):
        if not LOWER_DIR.exists():
            self.skipTest("source tree not available")
        builder_calls = 0
        tpl_helper_calls = 0
        raw_tpl_calls = 0
        raw_unary_calls = 0
        raw_emit_op_calls = 0

        for path in sorted(LOWER_DIR.glob("*.c")):
            txt = path.read_text()
            builder_calls += len(re.findall(r"\b_PyJitB_\w+\(", txt))
            tpl_helper_calls += len(re.findall(r"\bmj_(?:load|store)_tpl\(", txt))
            raw_tpl_calls += len(re.findall(r"\b_PyMethodJit_Be(?:Load|Store)Tpl\(", txt))
            raw_unary_calls += len(re.findall(r"\b_PyMethodJit_BeEmitUnary\(", txt))
            raw_emit_op_calls += len(re.findall(r"\b_PyMethodJit_BeEmitOp\(", txt))

        ebb_txt = EBB_C.read_text()
        builder_calls += len(re.findall(r"\b_PyJitB_\w+\(", ebb_txt))
        builder_calls += len(re.findall(r"\b_PyJitB_\w+\(", SINK_H.read_text()))

        self.assertGreaterEqual(builder_calls, 500)
        self.assertGreaterEqual(tpl_helper_calls, 350)
        self.assertEqual(raw_tpl_calls, 0, "lower/*.c must use mj_load_tpl / mj_store_tpl")
        self.assertEqual(raw_unary_calls, 0, "lower/*.c must use mj_emit_node(_PyJitB_*)")
        self.assertEqual(raw_emit_op_calls, 0, "lower/*.c must use mj_emit_node(_PyJitB_*)")
        self.assertIn(".allowed_mode = _PyJIT_MODE_METHOD", ebb_txt)
        self.assertIn(".allowed_stage = _PyJIT_STAGE_EXPANDED", ebb_txt)

    def test_tpl_slot_compile_time_type_safety(self):
        cc = shutil.which("gcc") or shutil.which("clang") or shutil.which("cc")
        if cc is None:
            self.skipTest("no C compiler available")

        preamble = """
#include <stdint.h>
typedef uint16_t _PyJitRef;
typedef struct { uint16_t idx; } JitTplSlot;
_Static_assert(sizeof(JitTplSlot) == sizeof(uint16_t), "zero-cost newtype");
#define JIT_TPL_SLOT(i) ((JitTplSlot){ .idx = (uint16_t)(i) })
struct MJBlockEmit;
static inline void mj_store_tpl(struct MJBlockEmit *be, JitTplSlot slot, _PyJitRef val) {
    (void)be; (void)slot; (void)val;
}
static inline _PyJitRef mj_load_tpl(struct MJBlockEmit *be, JitTplSlot slot, uint8_t rep) {
    (void)be; (void)rep; return slot.idx;
}
"""

        def _try_compile(body):
            with tempfile.TemporaryDirectory() as td:
                cfile = Path(td) / "probe.c"
                ofile = Path(td) / "probe.o"
                cfile.write_text(preamble + body)
                return subprocess.run(
                    [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(cfile), "-o", str(ofile)],
                    capture_output=True,
                    text=True,
                    timeout=30,
                )

        # Valid typed usage must compile cleanly under -std=c11 -Werror.
        ok = _try_compile("""
void f(struct MJBlockEmit *be, JitTplSlot s, _PyJitRef v) {
    mj_store_tpl(be, s, v);
    mj_store_tpl(be, JIT_TPL_SLOT(3), v);
    (void)mj_load_tpl(be, s, 1);
}
""")
        self.assertEqual(ok.returncode, 0, ok.stderr)

        # Swapping (slot, val) arguments must be a C11 compile error!
        swapped = _try_compile("""
void f(struct MJBlockEmit *be, JitTplSlot s, _PyJitRef v) {
    mj_store_tpl(be, v, s);
}
""")
        self.assertNotEqual(swapped.returncode, 0, "swapped (val, slot) must fail to compile")

        # Passing a raw uint16_t or _PyJitRef where JitTplSlot is expected must fail!
        raw_store = _try_compile("""
void f(struct MJBlockEmit *be, _PyJitRef v) {
    mj_store_tpl(be, 0, v);
}
""")
        self.assertNotEqual(raw_store.returncode, 0, "raw integer slot in mj_store_tpl must fail")

        raw_load = _try_compile("""
_PyJitRef f(struct MJBlockEmit *be, _PyJitRef v) {
    return mj_load_tpl(be, v, 1);
}
""")
        self.assertNotEqual(raw_load.returncode, 0, "passing _PyJitRef to mj_load_tpl must fail")


@unittest.skipUnless(
    HAS_JIT and _VALIDATE_FN is not None and _APPLY_FN is not None,
    "JIT rewrite sink C symbols not exported",
)
class TestConsumerScopedRewriteLegality(unittest.TestCase):
    """Direct C-API tests of allowed_mode / allowed_stage legality enforcement
    in _PyJitSimplify_ValidateRewrite and _PyJitSimplify_ApplyRewrite."""

    @classmethod
    def setUpClass(cls):
        if not GEN_OPS_H.exists():
            raise unittest.SkipTest("generated_jit_ops.h not available")
        cls.ops = _parse_op_ids()

    def _make_sink(self, *, allowed_mode=0, allowed_stage=0):
        log = []

        @_CONST_CB
        def cb_const(_ctx, rep, val):
            ref = 200 + len(log)
            log.append(("const", rep, val, ref))
            return ref

        @_EMIT_CB
        def cb_emit(_ctx, ins_p, args_p):
            ins = ins_p.contents
            ref = 200 + len(log)
            log.append(("op", ins.op, ins.rep, tuple(args_p[i] for i in range(ins.nargs)), ref))
            return ref

        sink = JitRewriteSink()
        sink.constant = cb_const
        sink.emit = cb_emit
        sink.allowed_mode = allowed_mode
        sink.allowed_stage = allowed_stage
        return sink, log, (cb_const, cb_emit)

    def _make_one_op(self, op_id, nargs=1, a0=1):
        rw = _PyJitRewrite(kind=_PyJIT_REWRITE_OPS, nops=1)
        rw.ops[0].op = op_id
        rw.ops[0].rep = _PyJIT_REP_I64
        rw.ops[0].nargs = nargs
        if nargs >= 1:
            rw.ops[0].args[0] = a0
        return rw

    def test_sink_size_preserves_abi_zero_growth(self):
        # allowed_mode + allowed_stage fit in the 2 trailing padding bytes.
        self.assertEqual(ctypes.sizeof(JitRewriteSink), ctypes.sizeof(_LegacyJitRewriteSink))

    def test_mode_scoped_op_legality_rejection(self):
        op_add = self.ops["_PyJIT_OP_arith_Add"]
        op_tpl_load = self.ops["_PyJIT_OP_tpl_Load"]
        op_loop = self.ops["_PyJIT_OP_trace_Loop"]
        op_poll = self.ops["_PyJIT_OP_trace_PollGuard"]
        op_arg = self.ops["_PyJIT_OP_trace_Arg"]

        # Unchecked default (0, 0) remains permissive for legacy callers.
        sink_any, _, _ka0 = self._make_sink(allowed_mode=0, allowed_stage=0)
        for op_id in (op_add, op_tpl_load, op_loop, op_poll, op_arg):
            rw = self._make_one_op(op_id, nargs=0)
            self.assertEqual(_VALIDATE_FN(ctypes.byref(rw), ctypes.byref(sink_any), None), 1)

        # Method-only op (tpl.Load): allowed in METHOD, rejected in TRACE & KERNEL.
        rw_tpl = self._make_one_op(op_tpl_load, nargs=0)
        for mode, expect in (
            (_PyJIT_MODE_METHOD, 1),
            (_PyJIT_MODE_TRACE, 0),
            (_PyJIT_MODE_KERNEL, 0),
        ):
            sink, log, _ka = self._make_sink(allowed_mode=mode)
            out = ctypes.c_uint16(_PyJIT_NO_REF)
            self.assertEqual(_VALIDATE_FN(ctypes.byref(rw_tpl), ctypes.byref(sink), None), expect)
            self.assertEqual(_APPLY_FN(ctypes.byref(rw_tpl), ctypes.byref(sink), ctypes.byref(out)), expect)
            if expect == 0:
                self.assertEqual(log, [])
                self.assertEqual(out.value, _PyJIT_NO_REF)

        # Trace/Kernel op (trace.Loop): rejected in METHOD, allowed in TRACE & KERNEL.
        rw_loop = self._make_one_op(op_loop, nargs=0)
        for mode, expect in (
            (_PyJIT_MODE_METHOD, 0),
            (_PyJIT_MODE_TRACE, 1),
            (_PyJIT_MODE_KERNEL, 1),
        ):
            sink, log, _ka = self._make_sink(allowed_mode=mode)
            self.assertEqual(_VALIDATE_FN(ctypes.byref(rw_loop), ctypes.byref(sink), None), expect)

        # Trace-only op (trace.PollGuard): rejected in METHOD and KERNEL.
        rw_poll = self._make_one_op(op_poll, nargs=0)
        for mode, expect in (
            (_PyJIT_MODE_METHOD, 0),
            (_PyJIT_MODE_TRACE, 1),
            (_PyJIT_MODE_KERNEL, 0),
        ):
            sink, _, _ka = self._make_sink(allowed_mode=mode)
            self.assertEqual(_VALIDATE_FN(ctypes.byref(rw_poll), ctypes.byref(sink), None), expect)

        # Kernel-only test op (trace.Arg): rejected in METHOD and TRACE.
        rw_arg = self._make_one_op(op_arg, nargs=0)
        for mode, expect in (
            (_PyJIT_MODE_METHOD, 0),
            (_PyJIT_MODE_TRACE, 0),
            (_PyJIT_MODE_KERNEL, 1),
        ):
            sink, _, _ka = self._make_sink(allowed_mode=mode)
            self.assertEqual(_VALIDATE_FN(ctypes.byref(rw_arg), ctypes.byref(sink), None), expect)

    def test_stage_scoped_legality_and_two_op_atomicity(self):
        op_add = self.ops["_PyJIT_OP_arith_Add"]
        op_complete = self.ops["_PyJIT_OP_frame_CompleteCall"]
        op_tpl_load = self.ops["_PyJIT_OP_tpl_Load"]

        # frame.CompleteCall is _PyJIT_LOWER_NONE: legal in TRACE EXPANDED/OPTIMIZED,
        # rejected in CODEGEN stage and rejected in METHOD mode!
        rw_cc = self._make_one_op(op_complete, nargs=0)
        for mode, stage, expect in (
            (_PyJIT_MODE_TRACE, _PyJIT_STAGE_EXPANDED, 1),
            (_PyJIT_MODE_TRACE, _PyJIT_STAGE_OPTIMIZED, 1),
            (_PyJIT_MODE_TRACE, _PyJIT_STAGE_CODEGEN, 0),
            (_PyJIT_MODE_METHOD, _PyJIT_STAGE_EXPANDED, 0),
        ):
            sink, log, _ka = self._make_sink(allowed_mode=mode, allowed_stage=stage)
            out = ctypes.c_uint16(_PyJIT_NO_REF)
            self.assertEqual(_APPLY_FN(ctypes.byref(rw_cc), ctypes.byref(sink), ctypes.byref(out)), expect)
            if expect == 0:
                self.assertEqual(log, [])

        # 2-op atomicity: ops[0] is legal arith.Add with inline IMM, ops[1] is illegal
        # tpl.Load in TRACE mode -> MUST decline atomically BEFORE emitting ops[0] or IMM!
        rw2 = _PyJitRewrite(kind=_PyJIT_REWRITE_OPS, nops=2)
        rw2.ops[0].op = op_add
        rw2.ops[0].rep = _PyJIT_REP_I64
        rw2.ops[0].nargs = 2
        rw2.ops[0].args[0] = 1
        rw2.ops[0].args[1] = _PyJIT_REWRITE_IMM
        rw2.ops[0].const_rep[1] = _PyJIT_REP_I64
        rw2.ops[0].const_val[1] = 42
        rw2.ops[1].op = op_tpl_load
        rw2.ops[1].rep = _PyJIT_REP_I64
        rw2.ops[1].nargs = 1
        rw2.ops[1].args[0] = _PyJIT_REWRITE_TEMP0

        sink_trace, log_trace, _ka = self._make_sink(
            allowed_mode=_PyJIT_MODE_TRACE, allowed_stage=_PyJIT_STAGE_OPTIMIZED
        )
        out = ctypes.c_uint16(_PyJIT_NO_REF)
        self.assertEqual(_APPLY_FN(ctypes.byref(rw2), ctypes.byref(sink_trace), ctypes.byref(out)), 0)
        self.assertEqual(log_trace, [], "illegal ops[1] must reject atomically with zero emissions")
        self.assertEqual(out.value, _PyJIT_NO_REF)

        # Invalid mode mask rejects even CONST rewrites cleanly (return 0, zero emissions).
        sink_bad, log_bad, _ka_bad = self._make_sink(allowed_mode=0x80)
        rw_const = _PyJitRewrite(kind=_PyJIT_REWRITE_CONST, rep=_PyJIT_REP_I64, imm=7)
        self.assertEqual(_APPLY_FN(ctypes.byref(rw_const), ctypes.byref(sink_bad), ctypes.byref(out)), 0)
        self.assertEqual(log_bad, [])


_RUNTIME_WORKLOAD = r"""
import array, collections, json

class Base:
    __slots__ = ("x", "y")
    def __init__(self, x, y):
        self.x = x
        self.y = y
    def score(self, k):
        return self.x * k + self.y

class Child(Base):
    def score(self, k):
        return super().score(k) + 1

def exercise_all(n):
    # Dicts (u8 + u16, str + int, probe1, non-interned compact ASCII)
    d = {f"key_{i:02d}": i * 3 for i in range(40)}
    fresh_keys = ["".join(["key_", f"{i:02d}"]) for i in range(40)]
    d_sum = 0
    for k in fresh_keys:
        d_sum += d[k]
    d["new_key"] = d_sum

    # Sets (ASCII char bitmap + int51 add/contains)
    s_chars = set("aeiouAEIOU0123456789")
    s_ints = set(range(10, 40))
    s_hits = 0
    for ch in "hello world 12345":
        if ch in s_chars:
            s_hits += 1
    for i in range(n):
        s_ints.add(i)
        if i in s_ints:
            s_hits += 1

    # Attr L1 / super / float neg / string concat / deque truth
    objs = [Child(i, i + 1) if (i & 1) else Base(i, i + 2) for i in range(n)]
    o_sum = 0
    for o in objs:
        o_sum += o.score(2)
    f_acc = 0.0
    for i in range(1, n + 1):
        f_acc += -(-float(i) * 0.5)
    dq = collections.deque([1, 2, 3])
    dq_sum = 0
    while dq:
        dq_sum += dq.popleft()

    # String concat + ascii char + equality
    parts = []
    for i in range(6):
        s = "p" + str(i) + "q"
        if s == "p3q":
            parts.append(s[1])
        else:
            parts.append(s[0])

    # Buffer 1D & 2D
    a1 = array.array("q", range(8))
    mv1 = memoryview(a1)
    for i in range(len(mv1)):
        mv1[i] = mv1[i] + 2
    b1_sum = sum(mv1)
    mv1.release()

    # Virtual iterators (enumerate, zip, slice) & generators
    xs = list(range(1, n + 1))
    ys = [x * 2 for x in xs]
    v_sum = 0
    for i, x in enumerate(xs, start=2):
        v_sum += i + x
    for a, b in zip(xs, ys):
        v_sum += a + b
    for v in xs[1:-1]:
        v_sum += v

    def gen(k):
        for j in range(k):
            got = yield j * 2
            if got is not None:
                yield got + j
        return k * 10

    g = gen(4)
    g_vals = [next(g)]
    g_vals.append(g.send(5))
    g_vals.extend(g)
    return [d_sum, d["new_key"], s_hits, o_sum, round(f_acc, 4), dq_sum, "".join(parts), b1_sum, v_sum, g_vals]

res = None
for _ in range(120):
    res = exercise_all(12)
print(json.dumps(res))
"""


@unittest.skipUnless(HAS_JIT, "JIT not available")
class TestRuntimeEquivalence(unittest.TestCase):
    """End-to-end runtime lockstep check across migrated lower/*.c paths."""

    def _run_mode(self, extra_env):
        env = os.environ.copy()
        env.update(extra_env)
        proc = subprocess.run(
            [sys.executable, "-c", _RUNTIME_WORKLOAD],
            env=env,
            capture_output=True,
            text=True,
            check=True,
            timeout=60,
        )
        return json.loads(proc.stdout)

    def test_lockstep_interp_method_and_trace(self):
        baseline = self._run_mode({"PYTHON_JIT": "off", "PYTHON_TRACE": "off"})
        method_always = self._run_mode({"PYTHON_JIT": "always", "PYTHON_TRACE": "off"})
        method_trace = self._run_mode({"PYTHON_JIT": "on", "PYTHON_TRACE": "on"})
        self.assertEqual(method_always, baseline)
        self.assertEqual(method_trace, baseline)


if __name__ == "__main__":
    unittest.main()

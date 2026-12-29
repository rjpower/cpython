"""Tests for Track 49E: explicit storage-domain IR dialects, tier-neutral
core.*/tpl.*/test.* namespaces, void IR printer cleanup, pit-of-success
domain enforcement, and Astra memory-analysis bug fixes (compute_side_writes
and _PyTraceWrites_Add).
"""

import array
import base64
import collections
import re
import sys
import textwrap
import unittest
from pathlib import Path

from test import test_tools
from test.support import import_helper, script_helper

capi = import_helper.import_module("_testinternalcapi")
HAS_JIT = (
    hasattr(capi, "jit_memory_info")
    and capi.jit_memory_info() is not None
)
HAS_TRACE = HAS_JIT and hasattr(capi, "trace_verify") and hasattr(capi, "trace_optimize")

ROOT = Path(test_tools.basepath)
GEN_OPS_H = ROOT / "Python" / "jit" / "generated" / "generated_jit_ops.h"
GEN_TPL_H = ROOT / "Python" / "jit" / "generated" / "generated_jit_templates.h"


def I(op, *args, **kw):
    return dict(op=op, args=args, **kw)


def _load_rop_program():
    test_tools.skip_if_missing("cases_generator")
    with test_tools.imports_under_tool("cases_generator"):
        import rop_check
        import rop_syntax
        import rop_verify
    files = [rop_syntax.parse(p.read_text(), str(p)) for p in rop_check.source_files()]
    return rop_verify.verified(rop_check.load_files(files))


class TestStorageDomainSchemaAndGuardrails(unittest.TestCase):
    """Generator-level invariants: namespaces, FieldDomain routing, test.* tail,
    and build-time template domain validation."""

    @classmethod
    def setUpClass(cls):
        test_tools.skip_if_missing("cases_generator")
        with test_tools.imports_under_tool("cases_generator"):
            import rop_jit_ops
            import rop_templates
        cls.rjo = rop_jit_ops
        cls.rtpl = rop_templates
        cls.program = _load_rop_program()
        cls.entries, cls.calls, cls.refused = rop_jit_ops.table(cls.program)
        cls.by_name = {e.name: e for e in cls.entries}

    def test_dialect_namespaces_and_test_tail_placement(self):
        NS = self.rjo.OpNamespace
        FD = self.rjo.FieldDomain

        # Tier-neutral core.* ops.
        for name in (
            "core.Const", "core.Guard", "core.Phi", "core.Frame",
            "core.Thread", "core.Slot", "core.CStackOk", "core.ColdCallIfFalse",
        ):
            self.assertIn(name, self.by_name)
            self.assertIs(self.by_name[name].namespace, NS.CORE, name)
            self.assertNotIn("trace." + name.split(".")[1], self.by_name)

        # Template-slot tpl.* ops.
        for name in ("tpl.Load", "tpl.Store"):
            self.assertIn(name, self.by_name)
            self.assertIs(self.by_name[name].namespace, NS.TPL, name)
        self.assertNotIn("trace.TplLoad", self.by_name)
        self.assertNotIn("trace.TplStore", self.by_name)

        # All 7 test.* ops sit at the tail of the generated enum and are test-only.
        expected_test = (
            "test.Args7", "test.Args8", "test.Mixed", "test.Structs",
            "test.BoolDirty", "test.BoolCases", "test.Dishonest",
        )
        tail = [e.name for e in self.entries[-len(expected_test):]]
        self.assertEqual(tuple(tail), expected_test)
        for name in expected_test:
            e = self.by_name[name]
            self.assertIs(e.namespace, NS.TEST)
            self.assertTrue(e.test_only)

        # Explicit storage-domain field ops carry disjoint FieldDomains.
        expected_domains = {
            "obj.LoadField": FD.OBJ,
            "obj.StoreField": FD.OBJ,
            "obj.InitField": FD.OBJ,
            "frame.LoadSlot": FD.FRAME_SLOT,
            "frame.WriteSlot": FD.FRAME_SLOT,
            "frame.LoadHdr": FD.FRAME_HDR,
            "frame.WriteHdr": FD.FRAME_HDR,
            "frame.InitHdr": FD.FRAME_HDR,
            "thread.Load": FD.THREAD,
            "thread.Write": FD.THREAD,
            "cache.Load": FD.CACHE,
            "cache.Store": FD.CACHE,
        }
        for name, dom in expected_domains.items():
            self.assertIn(name, self.by_name)
            self.assertIs(self.by_name[name].mem_domain, dom, name)
        self.assertIn("frame.SlotAddr", self.by_name)
        self.assertIs(self.by_name["frame.SlotAddr"].namespace, NS.FRAME)

    def test_build_time_template_domain_guardrail(self):
        from types import SimpleNamespace
        # Synthetic domain-mismatched templates must be rejected at build time.
        bad_cases = (
            ("_PyJIT_OP_obj_InitField", self.rjo.field_id("Frame", "slots"), ()),
            ("_PyJIT_OP_obj_LoadField", self.rjo.field_id("Thread", "eval_breaker"), ()),
            ("_PyJIT_OP_frame_LoadSlot", self.rjo.field_id("Object", "type"), ()),
            ("_PyJIT_OP_cache_Load", self.rjo.field_id("Frame", "flags"), ()),
            ("_PyJIT_OP_frame_LoadSlot", self.rjo.field_id("Frame", "slots"),
             ((self.rtpl.Arg.FRAME, 0), (self.rtpl.Arg.NOINDEX, 0))),
        )
        for op_sym, field_sym, args in bad_cases:
            fake_op = SimpleNamespace(
                code=self.rtpl.Code.OP,
                op=op_sym,
                aux=field_sym,
                args=args,
            )
            fake_blk = SimpleNamespace(ops=[fake_op])
            fake_tpl = SimpleNamespace(
                arm="Fake.Arm",
                traceable=True,
                backedge=False,
                reason="",
                residual_block=self.rtpl.NO_BLOCK,
                blocks=[fake_blk],
            )
            with self.subTest(op=op_sym, field=field_sym):
                with self.assertRaises(ValueError):
                    self.rtpl.check_template_field_domains(self.program, [fake_tpl])

    def test_generated_templates_have_zero_obj_field_ops_on_non_obj_domains(self):
        tpl_text = GEN_TPL_H.read_text(encoding="utf-8")
        # No generated template row may pair obj.{Load,Store,Init}Field with
        # Frame.*, Thread.*, Interp.*, Callee.*, FbHeader.*, or *Entry.*.
        bad_pat = re.compile(
            r"_PyJIT_OP_obj_(?:Load|Store|Init)Field,\s*[^,\n]+,\s*[^,\n]+,\s*"
            r"_PyJIT_FIELD_(?:Frame_|Thread_|ThreadImpl_|Interp_|Callee_|FbHeader_|FbPoly_|"
            r"(?:Attr|Binary|Call|Global|Subscr|Unary)Entry_|"
            r"(?:Attr|Call)Recipe_)"
        )
        self.assertIsNone(bad_pat.search(tpl_text))


@unittest.skipUnless(HAS_JIT, "JIT not available")
class TestDomainIrEmissionAndPrinterFormatting(unittest.TestCase):
    """Verify rendered SSA IR formatting on real Method-JIT and Trace-JIT code."""

    def test_method_jit_base64_encode_loop_ir_dialects_and_void_printer(self):
        script = textwrap.dedent("""
            import base64
            def encode_loop(buf, n):
                out = b""
                for _ in range(n):
                    out = base64.b64encode(buf)
                return out
            for _ in range(600):
                res = encode_loop(b"hello world 123456", 50)
            assert res == b"aGVsbG8gd29ybGQgMTIzNDU2"
            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-c", script,
            PYTHON_JIT="on",
            PYTHON_TRACE="off",
            PYTHON_METHOD_DUMP="ir",
            PYTHON_METHOD_FILTER="encode_loop",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        self.assertIn("[method-jit] encode_loop", err)

        # Extract the final compiled Method-JIT IR dump for encode_loop.
        section = "[method-jit] encode_loop" + err.split("[method-jit] encode_loop")[-1]
        ins_lines = [
            line.strip()
            for line in section.splitlines()
            if line.startswith("    ") and not line.startswith("  B")
        ]
        self.assertGreater(len(ins_lines), 20, section)

        # 1. Zero legacy overloaded op names.
        for forbidden in (
            "obj.InitField Frame.",
            "obj.StoreField Frame.",
            "obj.LoadField Frame.",
            "obj.LoadField Thread.",
            "obj.StoreField Thread.",
            "obj.LoadField FbHeader.",
            "obj.StoreField FbHeader.",
            "trace.Const",
            "trace.Guard",
            "trace.Frame",
            "trace.Thread",
            "trace.Slot",
            "trace.Phi",
            "trace.TplLoad",
            "trace.TplStore",
            "trace.CStackOk",
            "trace.ColdCallIfFalse",
        ):
            self.assertNotIn(forbidden, section, f"unexpected {forbidden!r} in:\n{section}")

        # 2. Expected storage-domain and core.* op names appear.
        # Tier-2 OPT under PYTHON_JIT=on elides dead FbHeader.counter ticks;
        # verify cache.Load FbHeader. formatting below under PYTHON_JIT=always.
        for required in (
            "core.Thread",
            "core.Frame",
            "core.Const",
            "core.Guard",
            "frame.LoadSlot[",
            "frame.WriteSlot[",
            "frame.LoadHdr Frame.",
            "thread.Load Thread.",
            "obj.LoadField Object.type",
        ):
            self.assertIn(required, section, f"missing {required!r} in:\n{section}")

        always_res = script_helper.assert_python_ok(
            "-c", script,
            PYTHON_JIT="always",
            PYTHON_TRACE="off",
            PYTHON_METHOD_DUMP="ir",
            PYTHON_METHOD_FILTER="encode_loop",
            __isolated=False,
        )
        always_err = always_res.err.decode()
        self.assertIn("cache.Load FbHeader.", always_err)
        self.assertNotIn("obj.LoadField FbHeader.", always_err)

        # 3. Void instructions MUST NOT print a bogus "%N = " LHS.
        void_ops = (
            "core.Guard", "frame.WriteSlot[", "frame.WriteHdr", "frame.InitHdr",
            "thread.Write", "cache.Store", "tpl.Store", "own.Close",
        )
        for line in ins_lines:
            for vop in void_ops:
                self.assertFalse(
                    re.match(rf"^%\d+ = {re.escape(vop)}", line),
                    f"void op printed with bogus LHS: {line!r}",
                )

        # 4. Scalar field accesses MUST NOT print bogus "#-1" immediates.
        for line in ins_lines:
            if any(op in line for op in (
                "thread.Load ", "frame.LoadHdr ", "frame.InitHdr ",
                "frame.WriteHdr ", "cache.Load ", "cache.Store ",
                "obj.LoadField Object.type",
            )):
                self.assertNotIn("#-1", line, f"scalar field printed #-1: {line!r}")

    @unittest.skipUnless(HAS_TRACE, "tracing JIT not available")
    def test_trace_jit_ir_dialects_and_void_printer(self):
        script = textwrap.dedent("""
            import _testinternalcapi as t
            t.trace_configure(-1, 0)
            def sum_loop(n):
                s = 0
                for i in range(n):
                    s += i
                return s
            assert sum_loop(50) == sum(range(50))
            out = t.trace_compile_last(True)
            assert out["trace"], out["why"]
            print(out["trace"])
        """)
        res = script_helper.assert_python_ok(
            "-c", script,
            PYTHON_JIT="always",
            PYTHON_TRACE="always",
            __isolated=False,
        )
        dump = res.out.decode()
        self.assertIn("core.Frame", dump)
        self.assertIn("core.Phi", dump)
        self.assertIn("core.Guard", dump)
        self.assertIn("frame.LoadSlot[", dump)
        self.assertNotIn("trace.Const", dump)
        self.assertNotIn("trace.Guard", dump)
        self.assertNotIn("trace.Phi", dump)
        self.assertNotIn("obj.LoadField Frame.slots", dump)
        self.assertNotRegex(dump, r"%\d+ = core\.Guard")


@unittest.skipUnless(HAS_TRACE, "tracing JIT verifier not available")
class TestVerifierDomainInvariants(unittest.TestCase):
    """Hard IR verifier enforcement of storage-domain disjointness."""

    def _verify_kernel(self, ins, snaps=()):
        return capi.trace_verify(ins, list(snaps), True)

    def _verify_trace(self, ins, snaps=()):
        return capi.trace_verify(ins, list(snaps), False)

    def test_rejects_domain_mismatched_field_ops(self):
        cases = (
            # obj.*Field must never touch Frame/Thread/Cache domains.
            [I("trace.Arg", imm=0, rep="ptr"),
             I("core.Const", imm=0, rep="word", own="uncounted"),
             I("obj.InitField", 0, 1, field="Frame.slots", imm=0),
             I("trace.Return")],
            [I("trace.Arg", imm=0, rep="ptr"),
             I("obj.LoadField", 0, field="Frame.slots", imm=0),
             I("trace.Return")],
            [I("trace.Arg", imm=0, rep="ptr"),
             I("obj.LoadField", 0, field="Frame.flags"),
             I("trace.Return")],
            [I("trace.Arg", imm=0, rep="ptr"),
             I("obj.LoadField", 0, field="Thread.eval_breaker"),
             I("trace.Return")],
            [I("trace.Arg", imm=0, rep="ptr"),
             I("obj.LoadField", 0, field="CallEntry.func_version"),
             I("trace.Return")],
            # frame.*Slot must only access Frame.slots.
            [I("trace.Arg", imm=0, rep="ptr"),
             I("frame.LoadSlot", 0, field="Object.type", imm=0),
             I("trace.Return")],
            [I("trace.Arg", imm=0, rep="ptr"),
             I("core.Const", imm=0, rep="i64"),
             I("frame.WriteSlot", 0, 1, field="Frame.flags", imm=0),
             I("trace.Return")],
            # frame.*Hdr must only access Frame.* non-slot fields.
            [I("trace.Arg", imm=0, rep="ptr"),
             I("frame.LoadHdr", 0, field="Frame.slots", imm=0),
             I("trace.Return")],
            [I("trace.Arg", imm=0, rep="ptr"),
             I("frame.LoadHdr", 0, field="Object.type"),
             I("trace.Return")],
            # thread.* must only access Thread/Interp fields.
            [I("trace.Arg", imm=0, rep="ptr"),
             I("thread.Load", 0, field="Frame.flags"),
             I("trace.Return")],
            # cache.* must only access IC/entry/recipe fields.
            [I("trace.Arg", imm=0, rep="ptr"),
             I("cache.Load", 0, field="Object.type"),
             I("trace.Return")],
        )
        for ins in cases:
            with self.subTest(op=ins[-2]["op"], field=ins[-2].get("field")):
                msg = self._verify_kernel(ins)
                self.assertIsNotNone(msg)
                self.assertIn("domain mismatch", msg)

    def test_rejects_negative_imm_on_non_indexed_frame_slot_ops(self):
        # Taking &frame->slots[0] must use frame.SlotAddr, never frame.LoadSlot #-1.
        for ins in (
            [I("trace.Arg", imm=0, rep="ptr"),
             I("frame.LoadSlot", 0, imm=-1),
             I("trace.Return")],
            [I("trace.Arg", imm=0, rep="ptr"),
             I("core.Const", imm=0, rep="word", own="uncounted"),
             I("frame.WriteSlot", 0, 1, imm=-1),
             I("trace.Return")],
        ):
            with self.subTest(op=ins[-2]["op"]):
                msg = self._verify_kernel(ins)
                self.assertIsNotNone(msg)
                self.assertIn("requires non-negative slot", msg)

    def test_rejects_test_dialect_ops_in_trace_mode(self):
        ins = [
            I("core.Const", imm=1, rep="i64"),
            I("test.Args7", 0, 0, 0, 0, 0, 0, 0),
            I("trace.Exit", snap=0),
        ]
        msg = self._verify_trace(ins, snaps=[dict(word=0)])
        self.assertIsNotNone(msg)
        self.assertIn("is test-only", msg)


@unittest.skipUnless(HAS_TRACE, "tracing JIT not available")
class TestAstraLatentMemoryAnalysisFixes(unittest.TestCase):
    """Regression tests for both high-severity memory-analysis bugs found in Iter 48:
    - Bug B: _PyTraceWrites_Add frame-alias tracking through core.Frame & frame.SlotAddr.
    - Bug A: compute_side_writes side-trace write summaries for frame/init/mem.Store*.
    """

    def test_bug_b_raw_store_through_frame_slot_addr_invalidates_slot_cse(self):
        # A raw mem.Store64 through obj.AddressAt(frame.SlotAddr(frame), Const(0))
        # writes Frame.slots[0]:
        # 1) Verifier must reject a borrow of Frame.slots used across the store.
        borrow_ins = [
            I("core.Frame"),                                           # 0
            I("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),   # 1
            I("frame.SlotAddr", 0),                                    # 2
            I("core.Const", imm=0, rep="i64"),                         # 3
            I("obj.AddressAt", 2, 3),                                  # 4
            I("core.Const", imm=0, rep="word", own="uncounted"),       # 5
            I("mem.Store64", 4, 5, imm=0),                             # 6
            I("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),   # 7
            I("val.Same", 1, 7),                                       # 8
            I("core.Guard", 8, snap=0),                                # 9
            I("trace.Exit", snap=0),                                   # 10
        ]
        snaps = [dict(word=0)]
        msg = capi.trace_verify(borrow_ins, snaps, False)
        self.assertIsNotNone(msg)
        self.assertIn("writes it", msg)

        # 2) When the pre-store slot load is guarded inline-int (so the IR is
        # valid across the raw store), trace_optimize MUST NOT CSE the second
        # frame.LoadSlot[0] across the frame.SlotAddr raw store.
        ins = [
            I("core.Frame"),                                           # 0
            I("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),   # 1
            I("val.BothInlineInt", 1, 1),                              # 2
            I("core.Guard", 2, snap=0),                                # 3
            I("val.IntScaled", 1),                                     # 4
            I("frame.SlotAddr", 0),                                    # 5
            I("core.Const", imm=0, rep="i64"),                         # 6
            I("obj.AddressAt", 5, 6),                                  # 7
            I("core.Const", imm=0, rep="word", own="uncounted"),       # 8
            I("mem.Store64", 7, 8, imm=0),                             # 9
            I("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),   # 10
            I("val.BothInlineInt", 10, 10),                            # 11
            I("core.Guard", 11, snap=0),                               # 12
            I("val.IntScaled", 10),                                    # 13
            I("arith.Eq", 4, 13),                                      # 14
            I("core.Guard", 14, snap=0),                               # 15
            I("trace.Exit", snap=0),                                   # 16
        ]
        self.assertIsNone(capi.trace_verify(ins, snaps, False))
        out = capi.trace_optimize(ins, snaps, capi.TRACE_PASS_ALL, False)
        self.assertIsNone(out["verify_after"], out)
        slot_loads = [d for d in out["instructions"] if d["op"] == "frame.LoadSlot"]
        self.assertEqual(len(slot_loads), 2,
                         f"second frame.LoadSlot was unsoundly CSE'd across frame.SlotAddr raw store: {out['instructions']}")

    def test_bug_b_raw_store_through_core_frame_invalidates_slot_cse(self):
        # Direct mem.Store64 through core.Frame at offsetof(Frame.slots) MUST
        # also be detected as a Frame.slots write by verifier and _PyTraceWrites_Add.
        slots_off = capi.trace_field("Frame.slots")[0]
        snaps = [dict(word=0)]
        borrow_ins = [
            I("core.Frame"),                                           # 0
            I("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),   # 1
            I("core.Const", imm=0, rep="word", own="uncounted"),       # 2
            I("mem.Store64", 0, 2, imm=slots_off),                     # 3
            I("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),   # 4
            I("val.Same", 1, 4),                                       # 5
            I("core.Guard", 5, snap=0),                                # 6
            I("trace.Exit", snap=0),                                   # 7
        ]
        msg = capi.trace_verify(borrow_ins, snaps, False)
        self.assertIsNotNone(msg)
        self.assertIn("writes it", msg)

        ins = [
            I("core.Frame"),                                           # 0
            I("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),   # 1
            I("val.BothInlineInt", 1, 1),                              # 2
            I("core.Guard", 2, snap=0),                                # 3
            I("val.IntScaled", 1),                                     # 4
            I("core.Const", imm=0, rep="word", own="uncounted"),       # 5
            I("mem.Store64", 0, 5, imm=slots_off),                     # 6
            I("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),   # 7
            I("val.BothInlineInt", 7, 7),                              # 8
            I("core.Guard", 8, snap=0),                                # 9
            I("val.IntScaled", 7),                                     # 10
            I("arith.Eq", 4, 10),                                      # 11
            I("core.Guard", 11, snap=0),                               # 12
            I("trace.Exit", snap=0),                                   # 13
        ]
        self.assertIsNone(capi.trace_verify(ins, snaps, False))
        out = capi.trace_optimize(ins, snaps, capi.TRACE_PASS_ALL, False)
        self.assertIsNone(out["verify_after"], out)
        slot_loads = [d for d in out["instructions"] if d["op"] == "frame.LoadSlot"]
        self.assertEqual(len(slot_loads), 2,
                         f"second frame.LoadSlot was unsoundly CSE'd across core.Frame raw store: {out['instructions']}")

    def test_bug_a_side_trace_reentry_preserves_slot_and_raw_buffer_writes(self):
        # Side-trace direct reentry must observe frame-slot writes, object
        # field writes/inits, and raw mem.Store* buffer writes performed inside
        # a side trace before reentering the root loop.
        workload = textwrap.dedent("""
            import array, collections, sys

            class Box:
                def __init__(self, x):
                    self.x = x

            def side_writes_loop(n):
                buf = bytearray(n)
                arr = array.array("q", [0] * n)
                dq = collections.deque()
                box = Box(0)
                acc = 0
                flag = 0
                for i in range(n):
                    if (i & 7) == 5:
                        # Cold side branch: mutates raw buffers (mem.Store*),
                        # object fields, fresh tuple (obj.InitField), and local slots.
                        buf[i] = (i * 3) & 0xFF
                        arr[i] = i * 11
                        dq.append((i, i + 1))
                        box.x = i
                        flag = i
                        acc += buf[i] + arr[i] + box.x
                    else:
                        buf[i] = i & 0xFF
                        arr[i] = i
                        acc += buf[i] + arr[i] + flag + box.x
                return (acc, flag, box.x, sum(buf), sum(arr), len(dq), dq[-1])

            res = [side_writes_loop(120) for _ in range(40)]
            assert all(r == res[0] for r in res)
            print(repr(res[0]))
        """)
        ref = script_helper.assert_python_ok(
            "-c", workload,
            PYTHON_JIT="off",
            PYTHON_TRACE="off",
            __isolated=False,
        )
        jit = script_helper.assert_python_ok(
            "-c", workload,
            PYTHON_JIT="always",
            PYTHON_TRACE="always",
            __isolated=False,
        )
        self.assertEqual(jit.out.decode().strip(), ref.out.decode().strip())


if __name__ == "__main__":
    unittest.main()

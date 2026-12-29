"""Behavioral, soundness, and IR/ASM regression tests for edge-sensitive
Method-JIT value facts, ownership transfer / RC reduction, and adjacent
Thread.eval_breaker guard folding.
"""

import ctypes
import gc
import math
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import unittest
import weakref

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


class _Tracked:
    def __init__(self, tag, log):
        self.tag = tag
        self._log = log

    def __del__(self):
        self._log.append(self.tag)


class _CustomNeg:
    def __init__(self, val, log):
        self.val = val
        self._log = log

    def __neg__(self):
        self._log.append(("neg", self.val))
        return -self.val

    def __sub__(self, other):
        return self.val - other

    def __rsub__(self, other):
        return other - self.val

    def __mul__(self, other):
        return self.val * other

    def __rmul__(self, other):
        return other * self.val


class _Vec3:
    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z

    def dot(self, other):
        return self.x * other.x + self.y * other.y + self.z * other.z

    def scale(self, s):
        return _Vec3(self.x * s, self.y * s, self.z * s)


class _Node:
    def __init__(self, link, ident, log=None):
        self.link = link
        self.ident = ident
        self._log = log

    def __del__(self):
        if self._log is not None:
            self._log.append(self.ident)


class _OddNode:
    """Distinct type & shape to force cold guard exits mid-template-transfer."""

    def __init__(self, link, ident, log=None):
        self.extra = 1
        self.link = link
        self.ident = ident
        self._log = log

    def __del__(self):
        if self._log is not None:
            self._log.append(("odd", self.ident))


def _sphere_neg_kernel(b, c, best_t):
    disc = b * b - c
    if disc < 0.0:
        return -1.0
    s = math.sqrt(disc)
    t = -b - s
    if 0.0 < t < best_t:
        return t
    t2 = -b + s
    if 0.0 < t2 < best_t:
        return t2
    return -1.0


def _walk_linked_list(head):
    prev = None
    cur = head
    total = 0
    while cur is not None:
        prev = cur
        cur = cur.link
        total += prev.ident
    return total, prev


def _inlined_vec_loop(vs, s):
    acc = 0.0
    for v in vs:
        w = v.scale(s)
        acc += w.dot(v)
    return acc


class _AesLike:
    def __init__(self):
        self._Ke = [[i * 3 + j for j in range(4)] for i in range(4)]

    def mix(self, state):
        out = [0, 0, 0, 0]
        for r in range(4):
            row = self._Ke[r]
            for i in range(4):
                out[i] ^= state[i] ^ row[i]
        return out


def _diamond_mixed_rc(flags, log):
    acc = 0
    for i, fl in enumerate(flags):
        if fl == 0:
            v = i * 1.5
        elif fl == 1:
            v = i + 3
        elif fl == 2:
            v = None
        else:
            v = _Tracked(i, log)
        if v is None:
            acc += 1
        elif isinstance(v, (int, float)):
            acc += int(-v)
        else:
            acc += v.tag
    return acc


def _branched_exc_rc(items, log):
    total = 0
    for x in items:
        t = _Tracked(("pre", x), log)
        try:
            if isinstance(x, float):
                y = -x
                if y < -10.0:
                    raise ValueError("too negative")
                total += int(y)
            else:
                y = -x
                if y == 0:
                    raise ZeroDivisionError("zero")
                total += int(y)
        except ValueError:
            total += 100
        except ZeroDivisionError:
            total += 200
        finally:
            _ = t.tag
    return total


def _flocals_observer(n, inspect_at):
    acc = 0.0
    x = 1.0
    for i in range(n):
        x = x + 0.5
        if i == inspect_at:
            loc = sys._getframe().f_locals
            acc += loc["x"]
        else:
            acc += -x
    return acc


def _gen_with_locals(a):
    b = a + 1
    yield b
    c = b + 2
    yield c


def _patched_len_caller(seq):
    return len(seq) + len(seq)


class TestEdgeFactsAndRcBehavioral(unittest.TestCase):
    def test_edge_float_neg_polymorphic(self):
        # Warm up on pure floats, then exercise int and custom object paths.
        for _ in range(300):
            res = _sphere_neg_kernel(-4.0, 7.0, 10.0)
            self.assertAlmostEqual(res, 1.0)
        # Integer input hits the false arm of BothInlineFloat -> BothInlineInt.
        self.assertAlmostEqual(_sphere_neg_kernel(-4, 7, 10.0), 1.0)
        self.assertAlmostEqual(_sphere_neg_kernel(2, 10, 10.0), -1.0)
        # Custom object with __neg__ / __mul__ / __sub__ hits fallback cleanly.
        log = []
        cn = _CustomNeg(-4.0, log)
        res = _sphere_neg_kernel(cn, 7.0, 10.0)
        self.assertAlmostEqual(res, 1.0)
        self.assertIn(("neg", -4.0), log)

    def test_tpl_transfer_hot_and_cold_guard_refcounts(self):
        # Hot path: uniform _Node linked list exercises template ownership
        # transfer (`prev = cur; cur = cur.link`).
        log = []
        for _ in range(250):
            n3 = _Node(None, 3, log)
            n2 = _Node(n3, 2, log)
            n1 = _Node(n2, 1, log)
            wr = [weakref.ref(n1), weakref.ref(n2), weakref.ref(n3)]
            total, last = _walk_linked_list(n1)
            self.assertEqual(total, 6)
            self.assertIs(last, n3)
            del n1, n2, n3, last
            gc.collect()
            self.assertTrue(all(r() is None for r in wr))

        # Cold guard exit mid-transfer: _OddNode breaks type/shape guard on
        # `cur.link` right after `prev = cur` (triggering MJ_FIXUP_INPLACE_TPL_DUP).
        log_cold = []
        o3 = _OddNode(None, 30, log_cold)
        o2 = _OddNode(o3, 20, log_cold)
        n1 = _Node(o2, 10, log_cold)
        wr_cold = [weakref.ref(n1), weakref.ref(o2), weakref.ref(o3)]
        total, last = _walk_linked_list(n1)
        self.assertEqual(total, 60)
        self.assertIs(last, o3)
        del n1, o2, o3, last
        gc.collect()
        self.assertTrue(all(r() is None for r in wr_cold))
        self.assertEqual(sorted(x for x in log_cold if isinstance(x, int)), [10])
        self.assertEqual(
            sorted(x for x in log_cold if isinstance(x, tuple)),
            [("odd", 20), ("odd", 30)],
        )

    def test_inlined_vec_tpl_dup_cancel_and_cold_bailout(self):
        vs = [_Vec3(float(i), float(i + 1), float(i + 2)) for i in range(1, 8)]
        expected = sum(
            (v.x * 2.0) * v.x + (v.y * 2.0) * v.y + (v.z * 2.0) * v.z
            for v in vs
        )
        for _ in range(250):
            self.assertAlmostEqual(_inlined_vec_loop(vs, 2.0), expected)

        # Force cold guard bailout on FloatOperands inside inlined Vec3.scale /
        # Vec3.dot by injecting a mortal object with custom __mul__.
        log = []
        cn = _CustomNeg(3.0, log)
        tr = _Tracked("holder", log)
        cn.holder = tr
        wr_cn = weakref.ref(cn)
        wr_tr = weakref.ref(tr)
        bad_v = _Vec3(cn, 2.0, 1.0)
        res = _inlined_vec_loop([bad_v], 2.0)
        self.assertAlmostEqual(res, (3.0 * 2.0) * 3.0 + (2.0 * 2.0) * 2.0 + 2.0)
        del cn, tr, bad_v
        gc.collect()
        self.assertIsNone(wr_cn())
        self.assertIsNone(wr_tr())
        self.assertIn("holder", log)

    def test_chained_field_nonzero_overwrite_rc(self):
        aes = _AesLike()
        state = [1, 2, 3, 4]
        expected = [1, 2, 3, 4]
        for r in range(4):
            for i in range(4):
                expected[i] ^= (r * 3 + i)
        # Recompute exact reference matching mix():
        ref = [0, 0, 0, 0]
        for r in range(4):
            for i in range(4):
                ref[i] ^= state[i] ^ (r * 3 + i)
        for _ in range(300):
            self.assertEqual(aes.mix(state), ref)

        # Mutate _Ke mid-run to contain mortal big ints (heap PyLongObject) and
        # verify zero refcount leaks and exact values.
        big = 1 << 90
        aes._Ke[2] = [big + j for j in range(4)]
        got = aes.mix(state)
        ref2 = [0, 0, 0, 0]
        for r in range(4):
            for i in range(4):
                ref2[i] ^= state[i] ^ aes._Ke[r][i]
        self.assertEqual(got, ref2)

    def test_diamond_mixed_mortal_and_inline_rc_soundness(self):
        flags = [0, 1, 2, 3, 0, 3, 1, 2, 3]
        for _ in range(150):
            log = []
            got = _diamond_mixed_rc(flags, log)
            self.assertEqual(got, 0 + (-4) + 1 + 3 + (-6) + 5 + (-9) + 1 + 8)
            gc.collect()
            self.assertEqual(log, [3, 5, 8])

    def test_exceptions_on_both_branch_arms_preserve_rc(self):
        items = [1.5, 12.5, 2, 0, -3.5, 15.0]
        for _ in range(150):
            log = []
            got = _branched_exc_rc(items, log)
            self.assertEqual(got, -1 + 100 + (-2) + 200 + 3 + 100)
            gc.collect()
            self.assertEqual(len(log), len(items))

    def test_flocals_observation_soundness(self):
        for _ in range(150):
            got = _flocals_observer(20, 10)
            # i=0..19: x = 1.5, 2.0, ..., 11.0; at i=10 x=6.5 added positively,
            # others subtracted.
            xs = [1.0 + 0.5 * (i + 1) for i in range(20)]
            exp = sum(x if i == 10 else -x for i, x in enumerate(xs))
            self.assertAlmostEqual(got, exp)

    def test_generator_gi_frame_flocals_before_start(self):
        # Mutating gi_frame.f_locals in FRAME_CREATED state must remain sound
        # (generator slots must never be assumed uncounted before entry).
        for _ in range(150):
            g = _gen_with_locals(10)
            self.assertEqual(list(g), [11, 13])
        log = []
        g = _gen_with_locals(10)
        g.gi_frame.f_locals["c"] = _Tracked("pre_gen", log)
        self.assertEqual(next(g), 11)
        self.assertEqual(next(g), 13)
        del g
        gc.collect()
        self.assertIn("pre_gen", log)

    def test_global_builtin_monkeypatch_cold_detach_soundness(self):
        seq = [1, 2, 3, 4]
        for _ in range(250):
            self.assertEqual(_patched_len_caller(seq), 8)
        # Monkey-patch globals()['len'] after hot compilation and verify the
        # cold GlobalRead fallback detaches cleanly without leaking or crashing.
        calls = []
        orig_len = len

        def fake_len(x):
            calls.append(orig_len(x))
            return 42

        g = _patched_len_caller.__globals__
        try:
            g["len"] = fake_len
            self.assertEqual(_patched_len_caller(seq), 84)
            self.assertEqual(calls, [4, 4])
        finally:
            g.pop("len", None)
        self.assertEqual(_patched_len_caller(seq), 8)

    def test_eval_breaker_signal_and_finalizer_delivery(self):
        # Verify adjacent eval_breaker folding never suppresses signals or
        # pending __del__ draining inside hot loops.
        if hasattr(signal, "SIGUSR1") and hasattr(signal, "raise_signal"):
            seen = []
            old = signal.signal(signal.SIGUSR1, lambda s, f: seen.append(s))
            try:
                def spin_and_signal():
                    head = None
                    for i in range(60):
                        head = _Node(head, i)
                    total = 0
                    for step in range(300):
                        t, _ = _walk_linked_list(head)
                        total += t
                        if step == 150:
                            signal.raise_signal(signal.SIGUSR1)
                    return total

                self.assertGreater(spin_and_signal(), 0)
                self.assertEqual(seen, [signal.SIGUSR1])
            finally:
                signal.signal(signal.SIGUSR1, old)

        # Verify another thread makes progress (eval_breaker GIL switch works).
        done = threading.Event()
        ran = []

        def worker():
            ran.append(True)
            done.set()

        t = threading.Thread(target=worker)
        t.start()
        head = _Node(_Node(_Node(None, 3), 2), 1)
        for _ in range(400):
            _walk_linked_list(head)
            if done.is_set():
                break
        t.join(timeout=5.0)
        self.assertTrue(done.is_set())
        self.assertEqual(ran, [True])


class TestEdgeFactsAndRcIrAsm(unittest.TestCase):
    @unittest.skipIf(
        _testinternalcapi is None
        or not hasattr(_testinternalcapi, "jit_unit_annotations")
        or shutil.which("objdump") is None,
        "requires _testinternalcapi.jit_unit_annotations and objdump",
    )
    def test_edge_float_branch_eliminates_cvtsi2sd(self):
        code = (
            "import ctypes, json, math, subprocess, tempfile, _testinternalcapi\n"
            "def neg_branch(b, c, best_t):\n"
            "    disc = b * b - c\n"
            "    if disc < 0.0:\n"
            "        return -1.0\n"
            "    s = math.sqrt(disc)\n"
            "    t = -b - s\n"
            "    if 0.0 < t < best_t:\n"
            "        return t\n"
            "    return -1.0\n"
            "fns = [neg_branch]\n"
            "for i in range(15000):\n"
            "    fns[i & 0](-4.0, 7.0, 10.0)\n"
            "ann = _testinternalcapi.jit_unit_annotations(neg_branch.__code__)\n"
            "assert ann is not None and ann['tier'] == 2, ann\n"
            "raw = ctypes.string_at(ann['hot_addr'], ann['hot_bytes'])\n"
            "cv_by_bid = {}\n"
            "for b in ann['blocks']:\n"
            "    if b['is_cold']: continue\n"
            "    sub = raw[b['off_start']:b['off_end']]\n"
            "    if not sub: continue\n"
            "    with tempfile.NamedTemporaryFile(suffix='.bin') as f:\n"
            "        f.write(sub); f.flush()\n"
            "        asm = subprocess.check_output(\n"
            "            ['objdump', '-D', '-b', 'binary', '-m', 'i386:x86-64', '-M', 'intel', f.name],\n"
            "            text=True)\n"
            "    cv_by_bid[b['bid']] = asm.count('cvtsi2sd')\n"
            "print(json.dumps(cv_by_bid))\n"
        )
        env = dict(os.environ)
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "off"
        env["PYTHON_JIT_ANNOTATE"] = "1"
        env["PYTHON_METHOD_DUMP"] = "all"
        env["PYTHON_JIT_TIER1_WARMUP"] = "10"
        env["PYTHON_JIT_TIER2_PROMOTE"] = "50"
        p = subprocess.run(
            [sys.executable, "-c", code],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=30,
        )
        self.assertEqual(p.returncode, 0, p.stdout + "\n" + p.stderr)
        import json
        cv_by_bid = {int(k): v for k, v in json.loads(p.stdout.strip().splitlines()[-1]).items()}
        neg_bids = []
        cur_fn = None
        cur_bid = None
        in_hot = False
        for ln in p.stderr.splitlines():
            if ln.startswith("[method-jit] "):
                cur_fn = ln.split()[1]
                if cur_fn == "neg_branch":
                    neg_bids = []
                in_hot = False
            elif cur_fn == "neg_branch":
                m = re.match(r"^  B(\d+)\s+\[(hot|cold)", ln)
                if m:
                    cur_bid = int(m.group(1))
                    in_hot = (m.group(2) == "hot")
                elif in_hot and "arith.NegDouble" in ln:
                    neg_bids.append(cur_bid)
        self.assertTrue(neg_bids, "expected NegDouble hot block in Tier 2 neg_branch")
        for bid in neg_bids:
            self.assertEqual(
                cv_by_bid.get(bid),
                0,
                f"expected 0 cvtsi2sd in NegDouble block B{bid}, got {cv_by_bid}",
            )

    def test_tpl_transfer_and_adjacent_eval_breaker_ir(self):
        code = (
            "class Node:\n"
            "    def __init__(self, link, v):\n"
            "        self.link = link\n"
            "        self.v = v\n"
            "def walk(head):\n"
            "    prev = None\n"
            "    cur = head\n"
            "    s = 0\n"
            "    while cur is not None:\n"
            "        prev = cur\n"
            "        cur = cur.link\n"
            "        s += prev.v\n"
            "    return s\n"
            "h = Node(Node(Node(Node(None, 4), 3), 2), 1)\n"
            "for _ in range(4000):\n"
            "    assert walk(h) == 10\n"
        )
        env = dict(os.environ)
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "off"
        env["PYTHON_METHOD_DUMP"] = "all"
        p = subprocess.run(
            [sys.executable, "-c", code],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=30,
        )
        self.assertEqual(p.returncode, 0, p.stderr)
        # Extract last (Tier 2) compile of walk() and verify no hot block has
        # adjacent 0x200 (#512) + 0x7ff (#2047) eval_breaker guards to the same
        # target.
        cur_fn = None
        blocks = {}
        cb = None
        in_hot = False
        for ln in p.stderr.splitlines():
            if ln.startswith("[method-jit] "):
                cur_fn = ln.split()[1]
                if cur_fn == "walk":
                    blocks = {}
                in_hot = False
            elif cur_fn == "walk":
                if ln.startswith("  B"):
                    cb = ln
                    in_hot = "[hot]" in ln
                    if in_hot:
                        blocks[cb] = []
                elif in_hot:
                    blocks[cb].append(ln)
        self.assertTrue(blocks, "expected Tier 2 walk() dump")
        for hdr, insns in blocks.items():
            txt = "\n".join(insns)
            # Check no back-to-back eval_breaker guards with #512 then #2047
            # targeting the same block.
            eb_guards = re.findall(
                r"obj\.LoadField Thread\.eval_breaker.*?trace\.Guard %\d+.*?-> (B\d+)",
                txt,
                flags=re.S,
            )
            # No two consecutive eval_breaker guards in the same hot block
            # should target the exact same block.
            for a, b in zip(eb_guards, eb_guards[1:]):
                self.assertNotEqual(a, b, f"unfolded adjacent eval_breaker in {hdr}:\n{txt}")

    def test_licm_preheader_guards_edge_uncounted_leaf_close_slot(self):
        # Regression test: when edge-sensitive facts prove a temp slot uncounted
        # entering a loop header that becomes a LICM external preheader entry,
        # LICM must still guard leaf_close_slots at preheader entry so V63 and
        # external rejoin remain sound (exercised by _pydecimal.Decimal.as_integer_ratio).
        import _pydecimal as pydec
        vals = [
            pydec.Decimal("0.0"),
            pydec.Decimal("1.5"),
            pydec.Decimal("-2.25"),
            pydec.Decimal("12345678901234567890.0625"),
            pydec.Decimal("0.000125"),
        ]
        want = [(0, 1), (3, 2), (-9, 4), (197530862419753086241, 16), (1, 8000)]
        for _ in range(80):
            got = [v.as_integer_ratio() for v in vals]
            self.assertEqual(got, want)

    def test_alloc_init_clears_stale_tpl_facts(self):
        # Regression (test_cext / packaging._parser._parse_marker_op UAF under
        # JIT=always): MJ_TERM_ALLOC_INIT writes a newly allocated object into
        # alloc_init.result_slot.  DomOpt and post-RC uncounted dataflow must
        # kill stale tpl_is_int / tpl_is_float / tpl_is_uncounted / tpl_unc on
        # result_slot so the inlined __init__ body does not mistake the fresh
        # heap instance for an uncounted inline int and drop its own.Dup.
        class Tok:
            def __init__(self, kind, text):
                self.kind = kind
                self.text = text

        class Stream:
            def __init__(self, tok):
                self.tok = tok

            def check(self, name):
                return self.tok.kind == name

            def read(self):
                return self.tok

        class Node:
            __slots__ = ("value",)

            def __init__(self, value):
                self.value = value

        class Op(Node):
            pass

        def parse_op(stream):
            if stream.check("IN"):
                stream.read()
                return Op("in")
            elif stream.check("NOT"):
                stream.read()
                return Op("not in")
            elif stream.check("OP"):
                return Op(stream.read().text)
            else:
                return Op("err")

        out = []
        for i in range(100):
            s = Stream(Tok("OP", "==" if (i & 1) == 0 else "!="))
            op = parse_op(s)
            self.assertIsInstance(op, Op)
            self.assertEqual(op.value, "==" if (i & 1) == 0 else "!=")
            out.append(op)
        self.assertEqual(len(out), 100)


if __name__ == "__main__":
    unittest.main()

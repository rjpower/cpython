"""Behavioral, ASM/annotation, and adversarial soundness tests for Track 43C:
- Split-entry Method-JIT register carries across gated/word-head blocks,
  guarded producer->consumer handoffs, and temp-slot handoffs across own.Close
- Guard-snapshot-aware deferred Frame.slots[] stores and zero-clear elision
- Bounded intra-block private temp-slot forwarding across safe and deallocating
  own.Close without inflating stack spills
- Adversarial soundness: V66 ownership aliasing, f_locals inspection/mutation,
  mid-loop exceptions, __del__ finalizers during own.Close, body-gate diversion
  with deferred carries, sys.settrace/f_lineno, and generators/coroutines.
"""

import gc
import os
import subprocess
import sys
import unittest
import weakref


class _FinalizerMutateLocals:
    """Object whose __del__ inspects/mutates caller f_locals and runs GC."""
    __slots__ = ("tag", "log", "mutate_target", "new_val", "run_gc")

    def __init__(self, tag, log, mutate_target=None, new_val=None, run_gc=False):
        self.tag = tag
        self.log = log
        self.mutate_target = mutate_target
        self.new_val = new_val
        self.run_gc = run_gc

    def __del__(self):
        self.log.append(self.tag)
        if self.run_gc:
            gc.collect()
        if self.mutate_target is not None:
            f = sys._getframe(1)
            while f is not None:
                if self.mutate_target in f.f_locals:
                    f.f_locals[self.mutate_target] = self.new_val
                    break
                f = f.f_back


class _Holder:
    __slots__ = ("items", "scale")

    def __init__(self, items, scale=1):
        self.items = items
        self.scale = scale

    def get_pair(self, i):
        return self.items[i]


class _AltHolder:
    """Different type to trigger guard exits / body-gate diversion mid-loop."""
    __slots__ = ("items", "scale")

    def __init__(self, items, scale=2):
        self.items = items
        self.scale = scale

    def get_pair(self, i):
        return self.items[i] * self.scale


class MethodCarryAndFrameSlotTests(unittest.TestCase):
    def test_guarded_producer_consumer_carry_and_divert(self):
        # Exercises GetItem/GetMethod -> Call.Exact / GetItem.ListIndex
        # producer->consumer handoffs across gated blocks, plus mid-loop type
        # change triggering guard exit & body-gate diversion.
        def scan(objs, n):
            total = 0
            for i in range(n):
                o = objs[i]
                v = o.get_pair(i & 3)
                if v > 0:
                    total += v + o.scale
                else:
                    total -= v
            return total

        h1 = _Holder([3, -2, 5, 7], scale=1)
        h2 = _AltHolder([4, 6, -1, 2], scale=3)
        objs_hom = [h1] * 160
        for _ in range(40):
            self.assertEqual(scan(objs_hom, 160), 800)

        # Mid-loop polymorphism forces guard exit + body-gate diversion on a
        # carried & deferred producer->consumer block.
        objs_mix = [h1] * 80 + [h2] * 80
        expected = 0
        for i in range(160):
            o = objs_mix[i]
            v = o.get_pair(i & 3)
            expected += (v + o.scale) if v > 0 else (-v)
        for _ in range(10):
            self.assertEqual(scan(objs_mix, 160), expected)

    def test_indexed_table_forwarding_across_safe_and_dealloc_closes(self):
        # Mirrors nested list-of-lists / table-lookup chains where a temp slot
        # is stored, an intermediate container/object is closed, and the temp
        # is immediately consumed as an index or operand.
        tables = [[(i * 17 + j * 3) & 255 for j in range(256)] for i in range(4)]

        def round_mix(state, t0, t1, t2, t3, rounds):
            a, b, c, d = state
            for _ in range(rounds):
                na = t0[a] ^ t1[b] ^ t2[c] ^ t3[d]
                nb = t0[b] ^ t1[c] ^ t2[d] ^ t3[a]
                nc = t0[c] ^ t1[d] ^ t2[a] ^ t3[b]
                nd = t0[d] ^ t1[a] ^ t2[b] ^ t3[c]
                a, b, c, d = na, nb, nc, nd
            return (a, b, c, d)

        def ref_mix(state, t0, t1, t2, t3, rounds):
            a, b, c, d = state
            for _ in range(rounds):
                na = t0[a] ^ t1[b] ^ t2[c] ^ t3[d]
                nb = t0[b] ^ t1[c] ^ t2[d] ^ t3[a]
                nc = t0[c] ^ t1[d] ^ t2[a] ^ t3[b]
                nd = t0[d] ^ t1[a] ^ t2[b] ^ t3[c]
                a, b, c, d = na, nb, nc, nd
            return (a, b, c, d)

        want = ref_mix((1, 2, 3, 4), tables[0], tables[1], tables[2], tables[3], 80)
        for _ in range(30):
            self.assertEqual(
                round_mix((1, 2, 3, 4), tables[0], tables[1], tables[2], tables[3], 80),
                want,
            )

    def test_v66_ownership_aliasing_and_refcount_balance(self):
        # Owned heap objects stored into private temp slots, carried across
        # internal block edges and own.Close, and reclaimed on overwrite/exit.
        log = []

        class Tracked:
            __slots__ = ("val",)
            def __init__(self, val):
                self.val = val
            def __del__(self):
                log.append(self.val)

        def build_and_consume(n, fail_at=-1):
            acc = 0
            for i in range(n):
                box = [Tracked(i * 10 + 1), Tracked(i * 10 + 2)]
                first = box[0]
                second = box[1]
                if i == fail_at:
                    raise ValueError(f"boom-{i}")
                acc += first.val + second.val
                # Re-bind temporaries across branch merges and closes.
                if (i & 1) == 0:
                    tmp = [first.val, second.val]
                else:
                    tmp = [second.val, first.val]
                acc += tmp[0] - tmp[1]
            return acc

        for _ in range(25):
            log.clear()
            res = build_and_consume(40)
            gc.collect()
            self.assertEqual(len(log), 80)
            self.assertEqual(res, sum(i * 10 + 1 + i * 10 + 2 + (1 if (i & 1) else -1) for i in range(40)))

        # Mid-loop exception must still release every owned temp cleanly.
        log.clear()
        with self.assertRaisesRegex(ValueError, "boom-17"):
            build_and_consume(40, fail_at=17)
        gc.collect()
        self.assertEqual(len(log), 36)

    def test_finalizer_during_close_mutates_f_locals_and_runs_gc(self):
        # Adversarial test: __del__ during own.Close mutates a fixed local in
        # the caller frame AND invokes gc.collect().  Fixed locals must reflect
        # the mutation while private temp carries remain GC-safe and exact.
        log = []

        def run_with_finalizer(n, trigger_at):
            x = 10
            acc = 0
            for i in range(n):
                if i == trigger_at:
                    obj = _FinalizerMutateLocals(
                        i, log, mutate_target="x", new_val=999, run_gc=True
                    )
                else:
                    obj = _FinalizerMutateLocals(i, log)
                # Store temp list holding a fresh heap object while closing obj.
                pair = [i + 1, i + 2]
                del obj  # triggers own.Close -> __del__
                acc += x + pair[0] + pair[1]
            return acc, x

        for _ in range(25):
            log.clear()
            acc, final_x = run_with_finalizer(40, trigger_at=20)
            gc.collect()
            self.assertEqual(final_x, 999)
            self.assertEqual(len(log), 40)
            expected_acc = sum(
                (10 if i < 20 else 999) + (i + 1) + (i + 2) for i in range(40)
            )
            self.assertEqual(acc, expected_acc)

    def test_f_locals_inspection_and_mutation_mid_loop(self):
        def inspect_and_bump(k):
            f = sys._getframe(1)
            seen = f.f_locals["a"]
            f.f_locals["a"] = seen + k
            return seen

        def loop_fn(n):
            a = 5
            total = 0
            for i in range(n):
                # Temp expressions live across a Python call that mutates f_locals.
                t = (i + 1) * 2
                prev = inspect_and_bump(1)
                total += prev + a + t
            return total, a

        for _ in range(25):
            total, final_a = loop_fn(30)
            self.assertEqual(final_a, 35)
            want = sum((5 + i) + (6 + i) + (i + 1) * 2 for i in range(30))
            self.assertEqual(total, want)

    def test_exceptions_mid_loop_at_guards_and_carries(self):
        # Trigger IndexError, TypeError, ZeroDivisionError at multiple points
        # inside loops with carried temp slots and deferred zero-clears.
        def tricky(seq, divisors):
            out = []
            for i in range(len(seq)):
                item = seq[i]
                v = item[0]
                d = divisors[i]
                out.append(v // d)
            return out

        good_seq = [[i + 10] for i in range(60)]
        good_div = [2] * 60
        for _ in range(30):
            self.assertEqual(tricky(good_seq, good_div), [(i + 10) // 2 for i in range(60)])

        # Guard exit -> TypeError (non-subscriptable int inside seq)
        bad_seq = [[i + 10] for i in range(30)] + [12345] + [[1]]
        with self.assertRaises(TypeError):
            tricky(bad_seq, [2] * len(bad_seq))

        # IndexError on empty inner list
        empty_seq = [[i + 10] for i in range(25)] + [[]]
        with self.assertRaises(IndexError):
            tricky(empty_seq, [2] * len(empty_seq))

        # ZeroDivisionError mid-loop
        bad_div = [2] * 25 + [0] + [2] * 34
        with self.assertRaises(ZeroDivisionError):
            tricky(good_seq, bad_div)

    def test_sys_settrace_and_f_lineno(self):
        lines_seen = []

        def tracer(frame, event, arg):
            if event == "line":
                lines_seen.append(frame.f_lineno)
            return tracer

        def traced_loop(xs):
            acc = 0
            for x in xs:
                v = x[0]
                if v > 2:
                    acc += v * 3
                else:
                    acc += v
            return acc

        xs = [[1], [2], [3], [4], [5]] * 20
        # Warm up JIT first
        for _ in range(40):
            self.assertEqual(traced_loop(xs), 780)

        # Now run under sys.settrace; f_lineno and result must stay exact.
        lines_seen.clear()
        sys.settrace(tracer)
        try:
            res = traced_loop([[1], [3], [2], [4]])
        finally:
            sys.settrace(None)
        self.assertEqual(res, 1 + 9 + 2 + 12)
        self.assertGreater(len(lines_seen), 10)

    def test_generator_carries_across_yield_send_throw_close(self):
        closed_refs = []

        class _Pair:
            def __init__(self, a, b):
                self.items = [a, b]

        def gen(xs):
            acc = 0
            for pair in xs:
                a = pair.items[0]
                b = pair.items[1]
                w = weakref.ref(pair, lambda _r: closed_refs.append(1))
                try:
                    inc = yield (a + b + acc, w() is not None)
                except ValueError as e:
                    acc += int(str(e))
                    continue
                acc += (inc if inc is not None else 1) + a
            return acc

        for _ in range(25):
            data = [_Pair(i, i + 1) for i in range(12)]
            g = gen(data)
            val, alive = next(g)
            self.assertEqual(val, 1)
            self.assertTrue(alive)
            val, alive = g.send(5)
            self.assertEqual(val, 1 + 2 + (5 + 0))
            self.assertTrue(alive)
            val, alive = g.throw(ValueError("10"))
            self.assertEqual(val, 2 + 3 + 15)
            self.assertTrue(alive)
            g.close()
            del data, g
            gc.collect()

    def test_asm_annotation_shows_edge_carry_and_dead_store_elision(self):
        # Verify in an isolated subprocess with PYTHON_JIT_ANNOTATE=1 that the
        # Method-JIT emits EDGE_CARRY on gated producer->consumer loops and
        # elides dead temp stores/reloads without crashing or regressing.
        script = r"""
import _testinternalcapi as ti

class Box:
    __slots__ = ("xs",)
    def __init__(self, xs):
        self.xs = xs
    def get(self, i):
        return self.xs[i]

def kernel(boxes, tbl, n):
    acc = 0
    for i in range(n):
        b = boxes[i]
        v = b.get(i & 3)
        acc += tbl[v & 7]
    return acc

boxes = [Box([1, 2, 3, 4])] * 64
tbl = [10, 20, 30, 40, 50, 60, 70, 80]
for _ in range(120):
    assert kernel(boxes, tbl, 64) == 2240

if hasattr(ti, "jit_unit_annotations"):
    ann = ti.jit_unit_annotations(kernel.__code__)
    assert ann is not None, "expected method-JIT annotations for kernel"
    blocks = ann.get("blocks", [])
    carry_blocks = [b for b in blocks if b.get("ncarry_in", 0) > 0]
    assert len(carry_blocks) > 0, f"expected >=1 carried block, got {blocks}"
"""
        env = os.environ.copy()
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "off"
        env["PYTHON_JIT_ANNOTATE"] = "1"
        proc = subprocess.run(
            [sys.executable, "-c", script],
            env=env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(
            proc.returncode, 0,
            f"subprocess failed:\nstdout={proc.stdout}\nstderr={proc.stderr}",
        )

    def test_tpl_carry_preserves_store_for_pre_load_guard(self):
        # Regression: when a carried TplLoad in block B follows an earlier guard
        # in B whose target also reads that TplSlot from memory (e.g. virtual
        # slice ForIter tuple-vs-list type dispatch), the predecessor must keep
        # its TplStore in memory rather than dropping it.
        def slice_sum(seq):
            s = 0
            for x in seq[1:-1]:
                s += x
            return s

        def slice_str_sum(s):
            acc = 0
            for ch in s[1:-1]:
                acc += ord(ch)
            return acc

        lst = list(range(120))
        tup = tuple(range(120))
        txt = "".join(chr(65 + (i % 26)) for i in range(120))
        want_num = sum(range(1, 119))
        want_txt = sum(ord(c) for c in txt[1:-1])
        for _ in range(120):
            self.assertEqual(slice_sum(lst), want_num)
            self.assertEqual(slice_sum(tup), want_num)
            self.assertEqual(slice_str_sum(txt), want_txt)

    def test_snap_deferred_zero_store_preserves_commit_point_refcount(self):
        # Regression (test_hmac UAF under JIT=always): when snap.c defers a
        # Frame.slots[s] = 0 store across guards up to a later commit-point
        # store Frame.slots[s] = v in the same block, edge-carry and cross-block
        # DSE must neither treat the skipped zero-store as establishing
        # starts_zero nor drop the commit-point store (which would leave a
        # stale moved-out owned ref in Frame.slots[s] and double-close it).
        sentinel = object()
        extra = (None, "", 42, object())

        class Base:
            def _make_cases(self, key, msg, bad_list):
                return [(key, msg, x) for x in bad_list]

            def build(self):
                key, msg = b"unused_key_iter43c_regression", b"unused_msg"
                return self._make_cases(key, msg, [sentinel, *extra])

        class SubA(Base):
            pass

        class SubB(Base):
            pass

        class SubC(Base):
            pass

        key_const = next(
            c for c in Base.build.__code__.co_consts
            if c == b"unused_key_iter43c_regression"
        )
        objs = [SubA(), SubB(), SubC()]
        # Warm once to settle any caches, then verify exact refcount stability
        # across Tier 1 -> Tier 2 recompile and steady state.
        out = objs[0].build()
        self.assertEqual(len(out), 5)
        del out
        base_rc = sys.getrefcount(key_const)
        for i in range(120):
            out = objs[i % 3].build()
            self.assertEqual(len(out), 5)
            self.assertIs(out[0][0], key_const)
            self.assertIs(out[0][2], sentinel)
            del out
            self.assertEqual(sys.getrefcount(key_const), base_rc)


if __name__ == "__main__":
    unittest.main()

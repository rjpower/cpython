import unittest
from test.test_trace_opt._support import *
from test.test_trace_opt._support import _EMIT



@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class DifferentialTests(unittest.TestCase):
    """The loops give the same results and leave the same counts with the
    passes as without them"""

    def run_loops(self, mode):
        rows = {}
        for mask in (0, ALL):
            rows[mask] = child(DIFF_PROGRAM.format(mask=mask, loops=DIFF_LOOPS), mode,
                               sides=True)
        for off, on in zip(rows[0], rows[ALL]):
            with self.subTest(mode=mode, loop=f"{off[0]}({off[1]})"):
                # Per loop: the results and the objects' counts.  The exits
                # follow the guards the passes keep (and, under forced
                # exits, every guard exits), so they are not compared.
                self.assertEqual(on[:4], off[:4])
                # Each loop's objects keep their counts
                self.assertEqual(on[3], [0] * len(on[3]))
        return rows

    def test_same_behaviour_with_and_without_the_passes(self):
        rows = self.run_loops("always")
        # Every loop compiles and runs under both masks: each call leaves
        # its trace at least once
        for mask in (0, ALL):
            for name, argsrc, _, _, exits in rows[mask]:
                with self.subTest(mask=mask, loop=f"{name}({argsrc})"):
                    self.assertGreater(exits, 0)

    def test_same_behaviour_under_forced_exits(self):
        self.run_loops("exits")



@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class LongTraceTests(unittest.TestCase):
    """The passes take work linear in the trace's length"""

    def test_long_trace_compiles_in_linear_work(self):
        # 300 and 1200 Unpack.Tuple words, each with ten loads, dups and
        # closes and its snapshots when emitted: the tuple's items are
        # visible, so CSE and pair cancellation leave little of them.
        # Emission and each pass do the work that the framework counts
        # (InternalDocs/trace_passes.md): about 4x for 4x the words, 5x if
        # n log n; a scan to the trace's end per dup made it 16x.
        sizes = (300, 1200)
        rows = [child(LONG_PROGRAM.format(words=words), "always") for words in sizes]
        for words, (result, why, _, work) in zip(sizes, rows):
            with self.subTest(words=words):
                self.assertEqual(result, (0, 9))
                self.assertEqual(why, "")
                self.assertGreater(work["emit"], 20 * words)
        (*_, short), (*_, long) = rows
        self.assertGreater(short["emit"], 0)
        for name, work in short.items():
            if work == 0:
                continue
            with self.subTest(name=name):
                self.assertLessEqual(long[name], 6 * work, (work, long[name]))



@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class Stage3CleanupTests(unittest.TestCase):
    """Regressions for C10 trace refusal fixes and fast native call gathering"""

    def test_inlined_materialize_kwargs_pending(self):
        # An inlined Call.Plan callee with **kwargs executes
        # MaterializeKwargs.Pending, writing the untouched bound **kwargs slot.
        program = textwrap.dedent("""
            import _testinternalcapi as t

            def f(x, **kw):
                return kw.get("a", x)

            def loop_empty(n):
                s = 0
                for i in range(n):
                    s += f(i)
                return s

            def loop_nonempty(n):
                s = 0
                for i in range(n):
                    s += f(i, a=i + 1)
                return s

            r1 = loop_empty(5000)
            c1 = t.trace_compile_last()
            r2 = loop_nonempty(5000)
            c2 = t.trace_compile_last()
            print(repr((r1, c1["why"], [f[0] for f in c1.get("lframes", [])],
                        r2, c2["why"], [f[0] for f in c2.get("lframes", [])])))
        """)
        res = script_helper.assert_python_ok(
            "-c", program, PYTHON_JIT="always", PYTHON_TRACE="on",
            __isolated=False)
        r1, why1, lf1, r2, why2, lf2 = ast.literal_eval(
            res.out.decode().splitlines()[-1])
        self.assertEqual(r1, sum(range(5000)))
        self.assertEqual(why1, "")
        self.assertEqual(lf1, ["loop_empty", "f"])
        self.assertEqual(r2, sum(i + 1 for i in range(5000)))
        self.assertEqual(why2, "")
        self.assertEqual(lf2, ["loop_nonempty", "f"])

    def test_inlined_bound_param_overwrite_and_delete(self):
        # Overwriting (HOME_OLD) and deleting (EVICT) bound parameter slots in
        # an inlined Call.Plan callee preserves reference counts cleanly.
        program = textwrap.dedent("""
            import sys
            import _testinternalcapi as t

            class Box:
                def __init__(self, v):
                    self.v = v

            def g(x, y=None):
                res = x.v + (0 if y is None else y.v)
                x = Box(res)
                del y
                return x.v

            def loop(n, a, b):
                s = 0
                for i in range(n):
                    s += g(a, b)
                return s

            a, b = Box(3), Box(4)
            rc_a = sys.getrefcount(a)
            rc_b = sys.getrefcount(b)
            r = loop(5000, a, b)
            c = t.trace_compile_last()
            print(repr((r, c["why"], [f[0] for f in c.get("lframes", [])],
                        sys.getrefcount(a) - rc_a, sys.getrefcount(b) - rc_b)))
        """)
        res = script_helper.assert_python_ok(
            "-c", program, PYTHON_JIT="always", PYTHON_TRACE="on",
            __isolated=False)
        r, why, lf, da, db = ast.literal_eval(res.out.decode().splitlines()[-1])
        self.assertEqual(r, 5000 * 7)
        self.assertEqual(why, "")
        self.assertEqual(lf, ["loop", "g", "Box.__init__"])
        self.assertEqual((da, db), (0, 0))

    def test_binary_int_rest_arm_rejects_unadmitted_ops(self):
        # Inline-int true divide and power must not select Binary.Int's rest
        # arm only to refuse on arith.IntAdmits' miss edge.
        program = textwrap.dedent("""
            import _testinternalcapi as t

            def div_loop(n):
                s = 0.0
                for i in range(1, n):
                    s += i / 2
                return s

            def pow_loop(n):
                s = 0
                for i in range(n):
                    s += (i & 3) ** 2
                return s

            r1 = div_loop(5000)
            c1 = t.trace_compile_last()
            r2 = pow_loop(5000)
            c2 = t.trace_compile_last()
            print(repr((r1, c1["why"], r2, c2["why"])))
        """)
        res = script_helper.assert_python_ok(
            "-c", program, PYTHON_JIT="always", PYTHON_TRACE="on",
            __isolated=False)
        r1, why1, r2, why2 = ast.literal_eval(res.out.decode().splitlines()[-1])
        self.assertEqual(r1, sum(i / 2 for i in range(1, 5000)))
        self.assertEqual(why1, "")
        self.assertEqual(r2, sum((i & 3) ** 2 for i in range(5000)))
        self.assertEqual(why2, "")

    def test_native_call_fast_gather_arities(self):
        # Exercise native builtin, class, and descriptor calls across arities
        # 0, 1, 2, 3, 4, and >4 (METH_NOARGS, METH_O, METH_FASTCALL, METH_VALUE).
        program = textwrap.dedent("""
            def exercise(n):
                d = {"k": 7}
                s = "AbCdAb"
                acc = 0
                for i in range(n):
                    # Builtins: 0, 1, 2, 3, 5 args
                    acc += len(s) + abs(-i) + pow(2, 3, 5) + max(1, 2, 3, 4, 5)
                    # Classes: 0, 1, 2, 3 args
                    acc += int() + int(i) + len(range(1, 5, 2)) + (slice(1, 4, 1).stop)
                    # Descriptors: 0-arg (n==1), 1-arg (n==2), 2-arg (n==3), 3-arg (n==4)
                    acc += len(s.lower()) + d.get("k") + d.get("missing", 2)
                    acc += len(s.replace("A", "x", 1))
                    lst = [i]
                    lst.append(i + 1)
                    acc += lst.pop()
                return acc

            print(exercise(2000))
        """)
        expected = sum(
            6 + i + 3 + 5 + 0 + i + 2 + 4 + 6 + 7 + 2 + 6 + (i + 1)
            for i in range(2000)
        )
        for jit, trace in (("off", "off"), ("always", "always")):
            with self.subTest(jit=jit, trace=trace):
                res = script_helper.assert_python_ok(
                    "-c", program, PYTHON_JIT=jit, PYTHON_TRACE=trace,
                    __isolated=False)
                self.assertEqual(int(res.out.decode().strip()), expected)

    def test_uncounted_borrow_survives_residual_call_json_dumps(self):
        # An uncounted borrowed load (e.g. None from InlineValues.values proven
        # ExactNone before a residual call) stays valid across the call and lets
        # json.dumps compile end-to-end with default passes enabled.
        program = textwrap.dedent("""
            import json, _testinternalcapi
            _testinternalcapi.trace_configure(10, 10)
            def run():
                data = [{"a": i, "b": [1, 2, 3]} for i in range(5)]
                out = None
                for _ in range(2000):
                    out = json.dumps(data)
                return out
            res = run()
            assert res.startswith('[{"a": 0'), res
            s = _testinternalcapi.trace_summary()
            assert s["roots_compiled"] >= 1, s
            assert s["aborts"].get("refused", 0) == 0, s
        """)
        script_helper.assert_python_ok(
            "-c", program, PYTHON_JIT="on", PYTHON_JIT_WARMUP="512",
            PYTHON_TRACE="on", __isolated=False)

    def test_unicode_ascii_char_return_facts_elide_dup_and_type_guard(self):
        # obj.UnicodeAsciiChar returns PyValue_NULL or an immortal exact
        # PyUnicode singleton: once guarded Present, own.Dup, val.IsObject,
        # and the PyUnicode_Type check all vanish.
        str_type = id(str)
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),          # 0: s
            I("trace.Arg", imm=1, rep="word", own="uncounted"),         # 1: idx
            I("obj.UnicodeAsciiChar", 0, 1, own="borrowed"),            # 2
            I("val.Present", 2),                                        # 3
            I("core.Guard", 3, snap=0),                                # 4
            I("own.Dup", 2, own="owned"),                               # 5
            I("val.IsObject", 5),                                       # 6
            I("core.Guard", 6, snap=1),                                # 7
            I("val.AsObject", 5),                                       # 8
            I("obj.LoadField", 8, field="Object.type", imm=-1),         # 9
            I("core.Const", imm=str_type, rep="ptr"),                  # 10
            I("arith.Eq", 9, 10),                                       # 11
            I("core.Guard", 11, snap=1),                               # 12
            I("own.Close", 5, snap=2),                                  # 13
            I("trace.Return"),                                          # 14
        ]
        snaps = [dict(word=0), dict(word=1, releases=[5]), dict(word=2)]
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_before"], out)
        self.assertIsNone(out["verify_after"], out)
        res_ops = ops(out)
        self.assertNotIn("own.Dup", res_ops)
        self.assertNotIn("own.Close", res_ops)
        self.assertNotIn("val.IsObject", res_ops)
        self.assertNotIn("obj.LoadField", res_ops)
        self.assertEqual(res_ops.count("core.Guard"), 1)

    def test_ascii_char_and_str1_extern_return_facts(self):
        str_type = id(str)
        ins = [
            I("trace.Arg", imm=0, rep="ptr"),                           # 0
            I("trace.Arg", imm=1, rep="size"),                          # 1
            I("obj.AsciiCharAt", 0, 1, own="borrowed"),                 # 2
            I("own.Dup", 2, own="owned"),                               # 3
            I("val.IsObject", 3),                                       # 4
            I("core.Guard", 4, snap=0),                                # 5
            I("val.AsObject", 3),                                       # 6
            I("obj.LoadField", 6, field="Object.type", imm=-1),         # 7
            I("core.Const", imm=str_type, rep="ptr"),                  # 8
            I("arith.Eq", 7, 8),                                        # 9
            I("core.Guard", 9, snap=0),                                # 10
            I("own.Close", 3, snap=1),                                  # 11
            I("trace.Return"),                                          # 12
        ]
        snaps = [dict(word=0, releases=[3]), dict(word=1)]
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_before"], out)
        self.assertIsNone(out["verify_after"], out)
        res_ops = ops(out)
        self.assertNotIn("own.Dup", res_ops)
        self.assertNotIn("own.Close", res_ops)
        self.assertNotIn("val.IsObject", res_ops)
        self.assertNotIn("core.Guard", res_ops)

    def test_readonly_dup_close_on_const_keeper_cancels(self):
        # A read-only own.Dup + own.Close on a value borrowed through a
        # core.Const pointer cancels when nothing between them can release
        # objects, and stays intact when an unrelated release intervenes.
        clean = [
            I("core.Const", imm=0x1000, rep="ptr"),                    # 0
            I("obj.LoadField", 0, field="Function.globals"),            # 1
            I("obj.LoadField", 1, field="Dict.keys"),                   # 2
            I("obj.LoadField", 2, field="UnicodeEntry.value",
              own="borrowed", keeper=2),                                # 3
            I("own.Dup", 3, own="owned"),                               # 4
            I("val.IsObject", 4),                                       # 5
            I("core.Guard", 5, snap=0),                                # 6
            I("own.Close", 4, snap=1),                                  # 7
            I("trace.Return"),                                          # 8
        ]
        out = optimize(clean, [dict(word=0, releases=[4]), dict(word=1)])
        self.assertIsNone(out["verify_before"], out)
        self.assertIsNone(out["verify_after"], out)
        self.assertNotIn("own.Dup", ops(out))
        self.assertNotIn("own.Close", ops(out))

        # With an intervening release (own.Close of an owned arg), a borrowed
        # core.Const keeper cannot be assumed alive across the release.
        intervening = [
            I("trace.Arg", imm=0, rep="word", own="owned"),             # 0
            I("core.Const", imm=0x1000, rep="ptr"),                    # 1
            I("obj.LoadField", 1, field="Function.globals"),            # 2
            I("obj.LoadField", 2, field="Dict.keys"),                   # 3
            I("obj.LoadField", 3, field="UnicodeEntry.value",
              own="borrowed", keeper=3),                                # 4
            I("own.Dup", 4, own="owned"),                               # 5
            I("own.Close", 0, snap=0),                                  # 6
            I("val.IsObject", 5),                                       # 7
            I("core.Guard", 7, snap=1),                                # 8
            I("own.Close", 5, snap=2),                                  # 9
            I("trace.Return"),                                          # 10
        ]
        snaps = [dict(word=0, releases=[5]), dict(word=1, releases=[5]), dict(word=2)]
        out2 = optimize(intervening, snaps)
        self.assertIsNone(out2["verify_before"], out2)
        self.assertIsNone(out2["verify_after"], out2)
        self.assertIn("own.Dup", ops(out2))

    def test_init_scalar_field_cse_across_python_call(self):
        # Immutable scalar `init` fields (e.g. CFunction.ml, MethodDef.flags)
        # survive wholesale runs_python calls for Load CSE.
        ins = [
            I("trace.Arg", imm=0, rep="ptr"),                           # 0: cfunc
            I("core.Const", imm=W, rep="word", own="uncounted"),       # 1: int arg
            I("obj.LoadField", 0, field="CFunction.ml"),                # 2
            I("obj.LoadField", 2, field="MethodDef.flags"),             # 3
            I("trace.Flush", imm=0, snap=0),                            # 4
            I("call.Str1", 1, imm=0, snap=0, own="owned"),              # 5
            I("obj.LoadField", 0, field="CFunction.ml"),                # 6
            I("obj.LoadField", 6, field="MethodDef.flags"),             # 7
            I("arith.Add", 3, 7),                                       # 8
            I("trace.Result", 8, imm=0),                                # 9
            I("own.Close", 5, snap=1),                                  # 10
            I("trace.Return"),                                          # 11
        ]
        snaps = [dict(word=0), dict(word=1)]
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_before"], out)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(ops(out).count("obj.LoadField"), 2)



@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class LoopReentryTests(unittest.TestCase):
    """Peeled root loop_reentry: side traces jump directly to trace.Loop when
    disjoint from peel_deps/peel_slot_reads, and fall back to root->entry when
    a peel dependency is mutated or a phi type guard fails."""

    def run_reentry(self, source, mode="on"):
        cfg = "t.trace_configure(4, 2)\n" if mode != "off" else ""
        script = textwrap.dedent("""
            import sys
            import _testinternalcapi as t
        """) + cfg + textwrap.dedent(source)
        res = script_helper.assert_python_ok(
            "-c", script, PYTHON_JIT="always", PYTHON_TRACE=mode, __isolated=False)
        return ast.literal_eval(res.out.decode().splitlines()[-1])

    def test_loop_reentry_50_50_branches_and_refcounts(self):
        src = """
            def f(xs, objs):
                total = 0
                ftot = 0.0
                last = objs[0]
                n = len(objs)
                for i, x in enumerate(xs):
                    if x & 1:
                        total += x
                        ftot += 0.5
                    else:
                        total += x * 3
                        ftot += 1.25
                        last = objs[i % n]
                return total, ftot, last

            xs = list(range(200))
            objs = [object() for _ in range(5)]
            before = [sys.getrefcount(o) for o in objs]
            out = [f(xs, objs) for _ in range(6)]
            res = [(a, b, objs.index(c)) for a, b, c in out]
            del out
            after = [sys.getrefcount(o) for o in objs]
            linked = t.trace_side_stats()["exits_linked"]
            print((res, [a - b for a, b in zip(after, before)], linked))
        """
        expected = self.run_reentry(src, mode="off")
        for mode in ("on", "always", "exits"):
            with self.subTest(mode=mode):
                got = self.run_reentry(src, mode=mode)
                self.assertEqual(got[0], expected[0])
                self.assertEqual(got[1], [0] * 5)
                if mode != "exits":
                    self.assertGreater(got[2], 100)

    def test_loop_reentry_peel_dep_mutation_fallback(self):
        src = """
            SCALE = 2

            class Box:
                def __init__(self, v):
                    self.v = v

            def mutate_all(n, box, data):
                global SCALE
                limit = 10
                acc = 0
                for i in range(n):
                    # Hoisted peel deps: global SCALE, attribute box.v,
                    # invariant local limit, and len(data).
                    step = SCALE + box.v + limit + len(data)
                    if i % 17 == 16:
                        SCALE += 1
                        box.v += 2
                        limit += 1
                        data.append(i)
                        acc += step + 1000
                    else:
                        acc += step
                return acc

            def run_once():
                global SCALE
                SCALE = 2
                return mutate_all(120, Box(3), [0, 1])

            out = [run_once() for _ in range(5)]
            print(out)
        """
        expected = self.run_reentry(src, mode="off")
        for mode in ("on", "always", "exits"):
            with self.subTest(mode=mode):
                self.assertEqual(self.run_reentry(src, mode=mode), expected)

    def test_loop_reentry_phi_type_change_fallback(self):
        src = """
            def type_flip(n, sentinel):
                acc = 0
                tag = sentinel
                for i in range(n):
                    if i == n - 10:
                        acc = float(acc) + 0.5
                        tag = 42
                    elif i & 1:
                        acc = acc + 2
                    else:
                        acc = acc + 1
                return acc, tag

            sentinel = object()
            rc0 = sys.getrefcount(sentinel)
            out = [type_flip(80, sentinel) for _ in range(5)]
            rc1 = sys.getrefcount(sentinel)
            print((out, rc1 - rc0))
        """
        expected = self.run_reentry(src, mode="off")
        for mode in ("on", "always", "exits"):
            with self.subTest(mode=mode):
                got = self.run_reentry(src, mode=mode)
                self.assertEqual(got[0], expected[0])
                self.assertEqual(got[1], 0)

    def test_loop_reentry_nested_side_writes_propagation(self):
        src = """
            def nested(n):
                factor = 1
                acc = 0
                for i in range(n):
                    if i % 4 == 0:
                        acc += i * factor
                    else:
                        # Depth-1 side writes invariant local `factor`;
                        # depth-2 nested side branches on i % 3 without writing `factor`.
                        factor = 2 if (i % 8 == 1) else factor
                        if i % 3 == 0:
                            acc += i * factor + 7
                        else:
                            acc += i * factor + 3
                return acc

            print([nested(120) for _ in range(5)])
        """
        expected = self.run_reentry(src, mode="off")
        for mode in ("on", "always", "exits"):
            with self.subTest(mode=mode):
                self.assertEqual(self.run_reentry(src, mode=mode), expected)



@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class InlineStringOpsTests(unittest.TestCase):
    """Inline trace lowerings for obj.UnicodeAsciiChar and obj.EqualStrings."""

    def _run_modes(self, src):
        base = script_helper.assert_python_ok(
            "-c", textwrap.dedent(src),
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        ).out.decode().strip()
        for mode in ("on", "always", "exits"):
            with self.subTest(mode=mode):
                got = script_helper.assert_python_ok(
                    "-c", textwrap.dedent(src),
                    PYTHON_JIT="on", PYTHON_TRACE=mode, __isolated=False,
                ).out.decode().strip()
                self.assertEqual(got, base)

    def test_unicode_ascii_char_all_kinds(self):
        src = """
            def scan(s):
                hits = 0
                non_ascii = 0
                n = len(s)
                i = 0
                while i < n:
                    ch = s[i]
                    if ch == "a" or ch == "\\n":
                        hits += 1
                    elif ord(ch) >= 128:
                        non_ascii += 1
                    i += 1
                return hits, non_ascii

            samples = [
                "ab\\ncd" * 40,                   # compact ASCII
                ("ab\\n\\xe9\\xff" * 40),          # compact Latin-1
                ("ab\\n\\u03b1\\u2603" * 40),      # compact UCS-2
                ("ab\\n\\U0001f600z" * 40),       # compact UCS-4
            ]
            out = [scan(s) for s in samples]
            # Warm on ASCII then mix all kinds through the same loop.
            for _ in range(4):
                out.extend(scan(s) for s in samples)
            print(out)
        """
        self._run_modes(src)

    def test_equal_strings_inline_lengths_and_kinds(self):
        src = """
            def compare_all(pairs):
                eq_cnt = 0
                ne_cnt = 0
                for a, b in pairs:
                    if a == b:
                        eq_cnt += 1
                    if a != b:
                        ne_cnt += 1
                return eq_cnt, ne_cnt

            # Construct non-identical string objects across all length buckets
            # (0, 1, 2..7, 8, >8) and kinds (ASCII, Latin-1, UCS-2, UCS-4),
            # including pre-hashed and unhashed strings.
            def fresh(s):
                return "".join(list(s))

            p = [
                ("", fresh("")),
                ("x", fresh("x")),
                ("x", "y"),
                ("true", fresh("true")),
                ("true", "trux"),
                ("abcdefgh", fresh("abcdefgh")),
                ("abcdefgh", "abcdefgx"),
                ("0123456789abcdef", fresh("0123456789abcdef")),
                ("0123456789abcdef", "0123456789abcdez"),
                ("0123456789abcdef", "01234567X9abcdef"),
                ("caf\\xe9", fresh("caf\\xe9")),
                ("caf\\xe9", "caf\\xe8"),
                ("hi\\u2603!", fresh("hi\\u2603!")),
                ("hi\\U0001f600!", fresh("hi\\U0001f600!")),
                ("hi\\U0001f600!", "hi\\U0001f601!"),
            ]
            # Populate cached hashes on half the pairs.
            for a, b in p[::2]:
                hash(a); hash(b)
            pairs = p * 25
            print(compare_all(pairs))
        """
        self._run_modes(src)


if __name__ == "__main__":
    unittest.main()

import unittest
from test.test_trace_backend._support import *
from test.test_trace_backend._support import _has_c_backtrace



class InlinedFrameTests(unittest.TestCase):
    """Exits inside inlined frames write each frame's homes and resume the
    innermost (Python/trace_exit.c).  Each trace enters at the root's
    backedge after the first iteration (i = 1) and pushes g[7]'s frame."""

    def run_root(self, fs, func, g, n, aux=None):
        code = func.__code__
        t = fs.compile(word_named(code, "TestBranch."))
        before = sys.getrefcount(g)
        result, entered = capi.trace_run(t, func, word_named(code, "Jump."), (g, n, aux))
        self.assertEqual(entered, 1)
        self.assertEqual(sys.getrefcount(g), before)
        return result, t

    def test_exit_at_depth_1(self):
        """The callee resumes at its return with y written (frame 1's home)
        and the caller's t written (frame 0's): the callee returns 100, and
        the loop goes on from i = 2"""
        g = Leaf(1)
        warm(outer, g, 3)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        y = fs.add("trace.Const", imm=100 << SHIFT, rep="scaled")
        t = fs.add("trace.Const", imm=1000 << SHIFT, rep="scaled")
        ret = word_named(Leaf.__getitem__.__code__, "Return.")
        fs.add("trace.Exit", snap=fs.snap("before", ret, homes=[
            (fs.slot(1, "y"), y, 1), (fs.slot(0, "t"), t, 0)]))
        result, trace = self.run_root(fs, outer, g, 4)
        self.assertEqual(result, 1000 + 100 + 3 + 4)
        self.assertEqual(capi.trace_code_info(trace)["exits"], [1])

    def test_exit_at_the_callees_first_word(self):
        """Resumed at its first word, the callee computes k + base from the
        subscript the push moved into it"""
        g = Leaf(10)
        warm(outer, g, 3)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        fs.add("trace.Exit", snap=fs.snap("before", 0))
        result, _ = self.run_root(fs, outer, g, 4)
        self.assertEqual(result, 10 + 17 + 12 + 13)

    def test_exit_at_depth_2(self):
        """Mid's frame holds inner, which a flush of its level stores (a
        home of frame 1); the leaf's y is frame 2's home; each returns
        to its caller's destination"""
        leaf = Leaf(1)
        g = Mid(leaf)
        warm(outer, g, 3, leaf)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Mid.__getitem__)
        inner = fs.add("own.Dup", fs.load(0, "aux"), own="owned")
        fs.push("inner", 9, Leaf.__getitem__, homes=[(fs.slot(1, "inner"), inner, 1)])
        y = fs.add("trace.Const", imm=100 << SHIFT, rep="scaled")
        ret = word_named(Leaf.__getitem__.__code__, "Return.")
        fs.add("trace.Exit", snap=fs.snap("before", ret, homes=[
            (fs.slot(1, "inner"), inner, 1, "keep"), (fs.slot(2, "y"), y, 2)]))
        result, trace = self.run_root(fs, outer, g, 4, leaf)
        self.assertEqual(result, 1 + 100 + 3 + 4)
        self.assertIsNone(fs.verify())
        # From the leaf's first word: inner[9] = 10
        fs.ins.pop()
        fs.snaps.pop()
        fs.add("trace.Exit", snap=fs.snap("before", 0, homes=[
            (fs.slot(1, "inner"), inner, 1, "keep")]))
        result, _ = self.run_root(fs, outer, g, 4, leaf)
        self.assertEqual(result, 1 + 10 + 3 + 4)

    def restored(self, value_ins, **kw):
        "What the callee returns when an exit restores y from value_ins"
        g = Leaf(1)
        warm(collect, g, 3)
        fs = FrameStack(collect.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        y = value_ins(fs)
        ret = word_named(Leaf.__getitem__.__code__, "Return.")
        fs.add("trace.Exit", snap=fs.snap("before", ret, homes=[(fs.slot(1, "y"), y, 1)]))
        result, _ = self.run_root(fs, collect, g, 3, **kw)
        self.assertEqual(result[0], 1)
        self.assertEqual(result[2], 3)
        return result[1]

    def test_restore_actions(self):
        cases = {
            "int": (lambda fs: fs.add("trace.Const", imm=-5 << SHIFT, rep="scaled"), -5),
            "bool": (lambda fs: fs.add("arith.Lt", fs.add("trace.Const", imm=1, rep="i64"),
                                       fs.add("trace.Const", imm=2, rep="i64")), True),
            "double": (lambda fs: fs.add("trace.Const", imm=2.5, rep="f64"), 2.5),
            "store uncounted": (lambda fs: fs.add(
                "val.FromIntScaled", fs.add("trace.Const", imm=9 << SHIFT, rep="scaled"),
                own="uncounted"), 9),
        }
        for name, (value, want) in cases.items():
            with self.subTest(restore=name):
                self.assertEqual(self.restored(value), want)

    def test_retired_callee_closes_its_committed_homes(self):
        """A flush commits the callee's owner home (a dup of aux) to its
        slot, the retirement closes it, and an exit of the caller alone at
        its call word runs the call again: the counts balance"""
        g = Leaf(1)
        aux = object()
        warm(outer, g, 3, aux)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        owned = fs.add("own.Dup", fs.load(0, "aux"), own="owned")
        retire_callee(fs, [(fs.slot(1, "y"), owned, 1)])
        call = word_named(outer.__code__, "GetItem.")
        fs.add("trace.Exit", snap=fs.snap("before", call))
        self.assertIsNone(fs.verify())
        before = sys.getrefcount(aux)
        result, trace = self.run_root(fs, outer, g, 4, aux=aux)
        self.assertEqual(sys.getrefcount(aux), before)
        self.assertEqual(result, outer(g, 4))
        self.assertEqual(capi.trace_code_info(trace)["exits"], [1])

    def test_owner_restores(self):
        """A borrowed word (the root's aux) is counted as the callee's home
        (DUP); an owner moves into it (STORE)"""
        aux = object()
        for name, value in (("dup", lambda fs: fs.load(0, "aux")),
                            ("store", lambda fs: fs.add("own.Dup", fs.load(0, "aux"),
                                                        own="owned"))):
            with self.subTest(restore=name):
                before = sys.getrefcount(aux)
                self.assertIs(self.restored(value, aux=aux), aux)
                self.assertEqual(sys.getrefcount(aux), before)

    def test_raise_exit_inside_the_callee(self):
        """A row raises inside the callee: the exception unwinds the callee's
        frame (its homes and the moved operands closed) and the caller's
        handler catches it with the caller's home written"""
        g = Leaf(1)
        warm(caught, g, 3)
        fs = FrameStack(caught.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        t = fs.add("trace.Const", imm=1000 << SHIFT, rep="scaled")
        y = fs.add("own.Dup", fs.load(0, "aux"), own="owned")
        add = word_named(Leaf.__getitem__.__code__, "Add.")
        homes = [(fs.slot(0, "t"), t, 0), (fs.slot(1, "y"), y, 1)]
        fs.add("obj.CheckExceptType", fs.thread, fs.load(0, "n"),
               snap=fs.snap("raise", add, homes))
        fs.add("trace.Exit", snap=fs.snap("before", add, homes))
        result, trace = self.run_root(fs, caught, g, 4, aux=object())
        self.assertEqual(result[:2], ("caught", 1000))
        self.assertIn("BaseException", result[2])
        self.assertEqual(capi.trace_code_info(trace)["exits"], [1, 0])

    def test_flush_at_depth_1_before_python(self):
        """A flush inside the callee stores the dirty homes of every frame
        and the callee's instr_ptr; Python that a row then runs sees both
        frames' values through its caller chain, and the exit after it keeps
        the committed homes"""
        seen = []

        class Spy:
            def __str__(self):
                # Names and ints only: the test counts g's references
                f = sys._getframe(1)
                callee, caller = f.f_locals, f.f_back.f_locals
                seen.append((f.f_code.co_name, callee["k"], callee["y"],
                             type(callee["self"]).__name__, f.f_back.f_code.co_name,
                             caller["t"], caller["i"]))
                return "spy"

        g = Leaf(1)
        warm(outer, g, 3)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        word = lambda v: fs.add("val.FromIntScaled",
                                fs.add("trace.Const", imm=v << SHIFT, rep="scaled"),
                                own="uncounted")
        y, t = word(55), word(1000)
        add = word_named(Leaf.__getitem__.__code__, "Add.")
        homes = [(fs.slot(1, "y"), y, 1), (fs.slot(0, "t"), t, 0)]
        fs.add("trace.Flush", snap=fs.snap("before", add, homes))
        committed = [h + ("keep",) for h in homes]
        spy = fs.load(0, "aux")
        text = fs.add("call.Str1", spy, own="owned",
                      snap=fs.snap("raise", add, committed))
        ret = word_named(Leaf.__getitem__.__code__, "Return.")
        fs.add("trace.Exit", snap=fs.snap("before", ret, committed, releases=[text]))
        self.assertIsNone(fs.verify())
        result, _ = self.run_root(fs, outer, g, 4, Spy())
        self.assertEqual(result, 1000 + 55 + 3 + 4)
        self.assertEqual(seen, [("__getitem__", 7, 55, "Leaf", "outer", 1000, 1)])

    def test_continuation_exit_at_depth_1(self):
        """A continuation exit inside the callee runs the rest of the
        callee's word (Add.Int, from its template's start) on the callee's
        frame with the homes written, then the callee goes on: y = 30 + 100"""
        g = Leaf(1)
        warm(outer, g, 3)
        code = Leaf.__getitem__.__code__
        add = word_named(code, "Add.")
        arm, _, a, b = capi.get_ir(code, True)[add][:4]
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        homes = [(a, fs.add("trace.Const", imm=30 << SHIFT, rep="scaled"), 1),
                 (b, fs.add("trace.Const", imm=100 << SHIFT, rep="scaled"), 1)]
        fs.add("trace.Exit", snap=fs.snap("before", add, homes, cont=(arm, 0, 0)))
        self.assertIsNone(fs.verify())
        result, trace = self.run_root(fs, outer, g, 4)
        self.assertEqual(result, 1 + 130 + 3 + 4)
        self.assertEqual(capi.trace_code_info(trace)["exits"], [1])

    def test_side_inlined_counts_exits_inside_callees(self):
        g = Leaf(1)
        warm(outer, g, 3)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        fs.add("trace.Exit", snap=fs.snap("before", 0))
        before = capi.trace_side_stats()["side_inlined"]
        self.run_root(fs, outer, g, 4)
        self.assertEqual(capi.trace_side_stats()["side_inlined"], before + 1)


if __name__ == "__main__":
    unittest.main()

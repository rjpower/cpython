import sys
import unittest


class EnumerateTraceLifetimeTests(unittest.TestCase):
    def test_enumerate_delayed_del_after_numeric_warmup(self):
        state = [0]

        class Item:
            __slots__ = ("name",)

            def __init__(self, name):
                self.name = name

            def __del__(self):
                if self.name == "e0":
                    state[0] = 100

        def hot(seq):
            acc = 0
            for i, x in enumerate(seq):
                if i == 0:
                    seq[0] = None
                x = None
                acc += state[0]
            return acc

        for _ in range(50):
            hot([0] * 100)
        state[0] = 0
        res = hot([Item("e0"), Item("e1"), Item("e2")])
        self.assertEqual((res, state[0]), (200, 100))

    def test_enumerate_premature_del_after_numeric_warmup(self):
        events = []

        class Item:
            __slots__ = ("name",)

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(("del", self.name))

        def hot(seq, clear_all):
            acc = 0
            for i, x in enumerate(seq):
                if clear_all:
                    seq[i] = None
                    x = None
                    events.append(("body", i))
                else:
                    acc += i + x
            events.append("after")
            return acc

        for _ in range(50):
            hot([0] * 100, False)
        events.clear()
        hot([Item("e0"), Item("e1")], True)
        self.assertEqual(
            events,
            [
                ("body", 0),
                ("del", "e0"),
                ("body", 1),
                ("del", "e1"),
                "after",
            ],
        )

    def test_enumerate_stale_en_result_into_numeric_tail(self):
        events = []

        class Item:
            __slots__ = ("name",)

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(("del", self.name))

        def consume(en, record):
            acc = 0
            for i, x in en:
                if record and i <= 2:
                    events.append(("step", i, x))
                acc += i + x
            return acc

        for _ in range(50):
            consume(enumerate([0] * 100), False)

        seq = [Item("e0")] + [1] * 80
        en = enumerate(seq)
        first_i, first_x = next(en)
        self.assertEqual(first_i, 0)
        seq[0] = None
        first_x = None
        events.clear()
        consume(en, True)
        self.assertEqual(
            events,
            [("del", "e0"), ("step", 1, 1), ("step", 2, 1)],
        )

    def test_enumerate_saved_pair_not_clobbered(self):
        events = []

        class Item:
            __slots__ = ("name",)

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(("del", self.name))

        def walk(en, seq, track):
            acc = 0
            for i, x in en:
                if track:
                    seq[i] = None
                    x = None
                    events.append(("body", i))
                else:
                    acc += i + x
            return acc

        for _ in range(50):
            s = [0] * 100
            walk(enumerate(s), s, False)

        seq = [Item("e0"), Item("e1"), Item("e2")]
        en = enumerate(seq)
        saved = next(en)
        seq[0] = None
        events.clear()
        walk(en, seq, True)
        # Because `saved` holds an extra reference to en->en_result, subsequent
        # steps allocate fresh tuples instead of refilling en->en_result; each
        # fresh tuple is released on unpack, so e1/e2 die at `x = None`.
        self.assertEqual(
            events,
            [("del", "e1"), ("body", 1), ("del", "e2"), ("body", 2)],
        )
        self.assertEqual(saved[0], 0)
        self.assertEqual(saved[1].name, "e0")
        saved = None
        en = None
        self.assertEqual(events[-1], ("del", "e0"))

    def test_enumerate_interleaved_manual_next_with_counted(self):
        events = []

        class Item:
            __slots__ = ("name",)

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(("del", self.name))

        def walk(seq, trigger):
            en = enumerate(seq)
            acc = 0
            for i, x in en:
                if trigger and i == 3:
                    seq[4] = Item("injected")
                    pair = next(en)
                    seq[4] = 0
                    pair = None
                    events.append("after-next")
                elif trigger and i == 5:
                    events.append("at-5")
                acc += i + (x if isinstance(x, int) else 0)
            return acc

        for _ in range(50):
            walk([1] * 40, False)

        events.clear()
        walk([1] * 40, True)
        self.assertEqual(events, ["after-next", ("del", "injected"), "at-5"])

    def test_zip_and_dict_items_trace_lifetimes(self):
        events = []

        class Item:
            __slots__ = ("name",)

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(("del", self.name))

        def walk_zip(xs, ys, track):
            acc = 0
            for a, b in zip(xs, ys):
                if track:
                    xs[0] = None
                    a = None
                    events.append(("zip-body", b))
                else:
                    acc += a + b
            events.append("zip-after")
            return acc

        for _ in range(50):
            walk_zip([1] * 100, list(range(100)), False)
        events.clear()
        walk_zip([Item("z0"), 2], [10, 20], True)
        self.assertEqual(
            events,
            [("zip-body", 10), ("del", "z0"), ("zip-body", 20), "zip-after"],
        )

        def walk_dict(d, track):
            acc = 0
            for k, v in d.items():
                if track and k == "a":
                    del d["a"]
                    v = None
                    events.append("dict-body")
                    break
                if not track:
                    acc += v
            events.append("dict-after")
            return acc

        for _ in range(50):
            walk_dict({"a": 1, "b": 2, "c": 3}, False)
        events.clear()
        walk_dict({"a": Item("d0"), "b": 2}, True)
        self.assertEqual(events, ["dict-body", ("del", "d0"), "dict-after"])


class TraceResidualCallInitTests(unittest.TestCase):
    def test_call_init_residual_temp_arg_lifetime_and_result(self):
        log = []

        class D:
            __slots__ = ("n",)

            def __init__(self, n):
                self.n = n

            def __del__(self):
                fr = sys._getframe(1)
                if fr.f_code.co_name == "__init__":
                    fr.f_locals["stage"] = 77
                log.append(fr.f_code.co_name)

        class Target:
            def __init__(self, x, y=1):
                for _ in range(2):
                    pass
                stage = 1
                x = 0
                self.v = stage + y

        def drive(n):
            acc = 0
            for i in range(n):
                t = Target(D(i), 8)
                acc += t.v
            return acc

        res = 0
        for _ in range(4):
            log.clear()
            res = drive(450)
        self.assertEqual(res, 38250)
        self.assertEqual(log[:3], ["__init__", "__init__", "__init__"])
        self.assertEqual(log[-3:], ["__init__", "__init__", "__init__"])

    def test_call_init_residual_multiple_temp_args_order(self):
        log = []

        class Tok:
            __slots__ = ("tag",)

            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                log.append((sys._getframe(1).f_code.co_name, self.tag))

        class Pair:
            def __init__(self, a, b):
                for _ in range(2):
                    pass
                a = None
                log.append(("mid",))
                b = None
                self.ok = 1

        def drive(n):
            acc = 0
            for _ in range(n):
                p = Pair(Tok("a"), Tok("b"))
                acc += p.ok
            return acc

        for _ in range(4):
            log.clear()
            res = drive(120)
        self.assertEqual(res, 120)
        self.assertEqual(
            log[-3:],
            [("__init__", "a"), ("mid",), ("__init__", "b")],
        )

    def test_call_init_residual_raises_inside_init(self):
        events = []

        class Arg:
            def __del__(self):
                events.append(("arg", sys._getframe(1).f_code.co_name))

        class Boom:
            def __init__(self, x, fail):
                for _ in range(2):
                    pass
                x = None
                if fail:
                    raise ValueError("init-boom")
                self.v = 1

            def __del__(self):
                events.append("self-del")

        def drive(n, fail_at):
            acc = 0
            for i in range(n):
                try:
                    b = Boom(Arg(), i == fail_at)
                    acc += b.v
                except ValueError:
                    events.append("caught")
            return acc

        for _ in range(4):
            events.clear()
            drive(120, -1)
        events.clear()
        res = drive(120, 100)
        self.assertEqual(res, 119)
        caught_idx = events.index("caught")
        # On the failing iteration, Arg.__del__ runs inside __init__ at `x = None`
        # before ValueError is raised; `self` stays referenced by the exception's
        # traceback frame until the `except` block finishes.
        self.assertEqual(events[caught_idx - 1:caught_idx + 2],
                         [("arg", "__init__"), "caught", "self-del"])

    def test_call_init_residual_non_none_return_typeerror(self):
        events = []

        class BadInit:
            def __init__(self, x, bad):
                for _ in range(2):
                    pass
                if bad:
                    return 42
                self.v = x

            def __del__(self):
                events.append("self-del")

        def drive(n, bad_at):
            acc = 0
            for i in range(n):
                try:
                    b = BadInit(i, i == bad_at)
                    acc += b.v
                except TypeError as exc:
                    events.append(("typeerr", "should return None" in str(exc)))
            return acc

        for _ in range(4):
            events.clear()
            drive(120, -1)
        events.clear()
        drive(120, 100)
        err_idx = events.index(("typeerr", True))
        self.assertEqual(events[err_idx - 1], "self-del")

    def test_call_init_residual_class_mutation_and_polymorphic(self):
        class A:
            def __init__(self, x):
                for _ in range(2):
                    pass
                self.v = x + 1

        class B:
            def __init__(self, x):
                for _ in range(2):
                    pass
                self.v = x + 100

        def drive(cls, n):
            acc = 0
            for i in range(n):
                acc += cls(i).v
            return acc

        for _ in range(4):
            self.assertEqual(drive(A, 120), sum(i + 1 for i in range(120)))
        self.assertEqual(drive(B, 120), sum(i + 100 for i in range(120)))

        def new_init(self, x):
            for _ in range(2):
                pass
            self.v = x + 1000

        A.__init__ = new_init
        self.assertEqual(drive(A, 120), sum(i + 1000 for i in range(120)))

    def test_call_init_residual_inside_inlined_caller(self):
        log = []

        class D:
            __slots__ = ()

            def __del__(self):
                log.append(sys._getframe(1).f_code.co_name)

        class Target:
            def __init__(self, x, y):
                for _ in range(2):
                    pass
                x = None
                self.v = y

        def make(y):
            return Target(D(), y).v

        def drive(n):
            acc = 0
            for i in range(n):
                acc += make(i)
            return acc

        for _ in range(4):
            log.clear()
            res = drive(150)
        self.assertEqual(res, sum(range(150)))
        self.assertEqual(log[-3:], ["__init__", "__init__", "__init__"])

    def test_call_init_kwargs_and_callex_parity(self):
        class Target:
            def __init__(self, x, y=1):
                for _ in range(2):
                    pass
                self.v = x + y

        def drive_kw(n):
            acc = 0
            for i in range(n):
                acc += Target(i, y=8).v
            return acc

        def drive_ex(n):
            acc = 0
            kw = {"y": 8}
            for i in range(n):
                acc += Target(*(i,), **kw).v
            return acc

        want = sum(i + 8 for i in range(150))
        for _ in range(4):
            self.assertEqual(drive_kw(150), want)
            self.assertEqual(drive_ex(150), want)


class WideUnpackLifetimeTests(unittest.TestCase):
    def _exercise_sequence(self, width):
        events = []

        class Victim:
            def __del__(self):
                events.append("del")

        class Obs:
            @property
            def v(self):
                return None

            @v.setter
            def v(self, val):
                events.append("setter")

        def src():
            yield Victim()
            yield 1
            yield 2
            yield from range(width - 3)

        tgts = ["x", "x", "obs.v"] + [f"v{i}" for i in range(width - 3)]
        ns = {}
        exec(
            f"def assign(src, obs, events):\n"
            f"    {', '.join(tgts)} = src()\n"
            f"    events.append('after')\n"
            f"    return v{width - 4}\n",
            ns,
        )
        last = ns["assign"](src, Obs(), events)
        return events, last

    def test_wide_unpack_sequence_overwritten_target_lifetime(self):
        for width in (255, 256, 257, 300):
            with self.subTest(width=width):
                events, last = self._exercise_sequence(width)
                self.assertEqual(events, ["del", "setter", "after"])
                self.assertEqual(last, width - 4)

    def test_wide_unpack_ex_overwritten_target_lifetime(self):
        for before, after in ((3, 252), (255, 0), (200, 60)):
            with self.subTest(before=before, after=after):
                events = []

                class Victim:
                    def __del__(self):
                        events.append("del")

                class Obs:
                    @property
                    def v(self):
                        return None

                    @v.setter
                    def v(self, val):
                        events.append("setter")

                extra = 4
                total_yield = before + extra + after

                def src():
                    yield Victim()
                    yield 1
                    yield 2
                    yield from range(total_yield - 3)

                b_tgts = ["x", "x", "obs.v"] + [f"b{i}" for i in range(before - 3)]
                a_tgts = [f"a{i}" for i in range(after)]
                tgts = b_tgts + ["*mid"] + a_tgts
                ns = {}
                exec(
                    f"def assign(src, obs, events):\n"
                    f"    {', '.join(tgts)} = src()\n"
                    f"    events.append('after')\n"
                    f"    return mid\n",
                    ns,
                )
                mid = ns["assign"](src, Obs(), events)
                self.assertEqual(events, ["del", "setter", "after"])
                self.assertEqual(len(mid), extra)

    def _exercise_unwind(self, width):
        events = []

        class Victim:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        class BoomObs:
            @property
            def v(self):
                return None

            @v.setter
            def v(self, val):
                events.append("boom")
                raise RuntimeError("setter-failed")

        def src():
            yield Victim("t0")
            yield Victim("t1")
            yield Victim("t2")
            yield Victim("t3")
            yield Victim("t4")
            yield from range(width - 5)

        tgts = ["x", "obs.v"] + [f"v{i}" for i in range(width - 2)]
        ns = {}
        exec(
            f"def assign(src, obs, events):\n"
            f"    try:\n"
            f"        {', '.join(tgts)} = src()\n"
            f"    except RuntimeError:\n"
            f"        events.append('caught')\n"
            f"    return x\n",
            ns,
        )
        kept = ns["assign"](src, BoomObs(), events)
        # t0 stays alive in `x`; remaining unstored targets t2, t3, t4 die in
        # LIFO stack-unwind order before `except`; t1 stays in the setter's
        # traceback frame until `except` exits.
        self.assertEqual(
            events,
            ["boom", "t2", "t3", "t4", "caught", "t1"],
        )
        self.assertEqual(kept.tag, "t0")
        kept = None
        self.assertEqual(events[-1], "t0")

    def test_wide_unpack_256_exception_unwind_lifo_order(self):
        for width in (255, 256, 260):
            with self.subTest(width=width):
                self._exercise_unwind(width)

    def test_wide_unpack_256_errors(self):
        tgts = [f"v{i}" for i in range(256)]
        ns = {}
        exec(f"def assign(seq):\n    {', '.join(tgts)} = seq\n", ns)
        with self.assertRaises(TypeError):
            ns["assign"](123)
        with self.assertRaises(ValueError):
            ns["assign"](range(255))
        with self.assertRaises(ValueError):
            ns["assign"](range(257))

        star_tgts = [f"v{i}" for i in range(255)] + ["*rest", "last"]
        ns2 = {}
        exec(f"def assign_ex(seq):\n    {', '.join(star_tgts)} = seq\n", ns2)
        with self.assertRaises(ValueError):
            ns2["assign_ex"](range(255))

    def test_wide_unpack_256_chained_and_discard(self):
        events = []

        class Victim:
            def __del__(self):
                events.append("del")

        class Obs:
            @property
            def v(self):
                return None

            @v.setter
            def v(self, val):
                events.append("setter")

        tgts = ["x", "x", "obs.v"] + [f"v{i}" for i in range(254)]
        ns = {}
        exec(
            f"def assign(src, obs, events):\n"
            f"    a = {', '.join(tgts)} = src()\n"
            f"    events.append('after')\n"
            f"    return len(a)\n",
            ns,
        )
        # Chained assignment `a = x, x, obs.v, ... = tuple(...)`: `a` still
        # holds the original tuple, so Victim stays alive until `a` is freed.
        out = ns["assign"](lambda: (Victim(), 1, 2) + tuple(range(254)), Obs(), events)
        self.assertEqual(out, 257)
        self.assertEqual(events, ["setter", "after", "del"])


if __name__ == "__main__":
    unittest.main()

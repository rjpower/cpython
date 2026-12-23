import sys
import types
import unittest
import weakref

E = sys.monitoring.events
TOOL_ID = 3


class _MonitorHelper:
    def __init__(self, target_code, *, events_to_register=(E.LINE,)):
        self.target = target_code
        self.events_to_register = events_to_register
        self.events = []

    def __enter__(self):
        sys.monitoring.use_tool_id(TOOL_ID, "iter51a")
        if E.LINE in self.events_to_register:
            sys.monitoring.register_callback(TOOL_ID, E.LINE, self._on_line)
        if E.BRANCH_LEFT in self.events_to_register:
            sys.monitoring.register_callback(TOOL_ID, E.BRANCH_LEFT, self._on_bl)
        if E.BRANCH_RIGHT in self.events_to_register:
            sys.monitoring.register_callback(TOOL_ID, E.BRANCH_RIGHT, self._on_br)
        return self

    def __exit__(self, *exc):
        sys.monitoring.set_events(TOOL_ID, 0)
        for ev in self.events_to_register:
            sys.monitoring.register_callback(TOOL_ID, ev, None)
        sys.monitoring.free_tool_id(TOOL_ID)

    def _on_line(self, code, line):
        if code is self.target:
            self.events.append(("L", line - code.co_firstlineno))

    def _on_bl(self, code, offset, dest):
        if code is self.target:
            self.events.append("BL")

    def _on_br(self, code, offset, dest):
        if code is self.target:
            self.events.append("BR")


class Iter51AR10P0FixesTests(unittest.TestCase):
    # ---- Bug #1: Transactional call classification & FUNC_VERSION_UNSET == 0 ----

    def test_call_exact_with_unversioned_function_type(self):
        def h():
            return 1

        def other():
            return 7

        h_same = types.FunctionType(h.__code__, {})
        h_diff = types.FunctionType(other.__code__, {})

        def f(fn, n):
            t = 0
            for _ in range(n):
                t += fn()
            return t

        self.assertEqual(f(h, 5), 5)
        self.assertEqual(f(h_same, 200), 200)
        self.assertEqual(f(h_diff, 200), 1400)
        self.assertEqual(f(h, 50), 50)

    def test_call_bound_exact_with_unversioned_function_type(self):
        class C:
            def m(self):
                return 1

        def other(self):
            return 2

        c = C()
        bm2 = types.MethodType(types.FunctionType(other.__code__, {}), c)

        def f(fn, n):
            t = 0
            for _ in range(n):
                t += fn()
            return t

        self.assertEqual(f(c.m, 5), 5)
        self.assertEqual(f(bm2, 200), 400)
        self.assertEqual(f(c.m, 50), 50)

    def test_call_poly_exact_with_unversioned_function_type(self):
        def a(x):
            return x + 1

        def b(x):
            return x + 2

        def other(x):
            return x + 3

        c = types.FunctionType(other.__code__, {})

        def f(n):
            t = 0
            for i in range(n):
                t += (a, b, c)[i % 3](i)
            return t

        expected_10 = sum(i + (i % 3) + 1 for i in range(10))
        expected_300 = sum(i + (i % 3) + 1 for i in range(300))
        self.assertEqual(f(10), expected_10)
        self.assertEqual(f(300), expected_300)

    def test_call_kw_and_callex_with_unversioned_function_type(self):
        def g(a, b=10):
            return a * 3 + b

        def g_other(a, b=20):
            return a * 5 + b

        g_v0 = types.FunctionType(g_other.__code__, {}, argdefs=(20,))

        def run_kw(fn, n):
            t = 0
            for i in range(n):
                t += fn(i, b=2)
            return t

        def run_ex(fn, n):
            t = 0
            for i in range(n):
                args = (i, 2)
                t += fn(*args)
            return t

        self.assertEqual(run_kw(g, 10), sum(i * 3 + 2 for i in range(10)))
        self.assertEqual(run_kw(g_v0, 200), sum(i * 5 + 2 for i in range(200)))
        self.assertEqual(run_kw(g, 50), sum(i * 3 + 2 for i in range(50)))

        self.assertEqual(run_ex(g, 10), sum(i * 3 + 2 for i in range(10)))
        self.assertEqual(run_ex(g_v0, 200), sum(i * 5 + 2 for i in range(200)))
        self.assertEqual(run_ex(g, 50), sum(i * 3 + 2 for i in range(50)))

    # ---- Bug #2: LICM SAFE_DEALLOC + post-LICM dom_opt + external entry adapter ----

    def test_licm_safe_dealloc_nested_loop_verify_and_result(self):
        def f(n):
            t = 0
            i = 0
            while True:
                i += 1
                if i > n:
                    break
                t += i % 3
            for a in range(3):
                for b in range(n // 3):
                    t += a * b
            return t

        self.assertEqual(f(0), 0)
        self.assertEqual(f(7), 10)
        for _ in range(500):
            self.assertEqual(f(7), 10)

    def test_licm_safe_dealloc_reassigned_del_object(self):
        del_count = 0

        class D:
            def __init__(self, v):
                self.v = v

            def __add__(self, o):
                return D(self.v + o)

            __radd__ = __add__

            def __del__(self):
                nonlocal del_count
                del_count += 1

        def f(n, z):
            t = 0
            i = 0
            while True:
                i += 1
                if i > n:
                    break
                t += i % 3
            t = z
            for a in range(3):
                for b in range(n // 3):
                    t += a * b
            return t

        r = f(7, D(0))
        self.assertEqual(r.v, 3)
        del r
        self.assertEqual(del_count, 7)

    def test_licm_preheader_empty_jump_aliased_header(self):
        # Empty-jump threading can alias multiple words onto the same loop
        # header block.  When LICM creates a preheader `ph` and post-LICM
        # dom_opt wraps `ph` with an external-entry adapter, every aliased
        # word entry must redirect through `ph` (never directly to `h`
        # bypassing hoisted tpl_Store initializations).
        import io
        import mailbox
        import os
        import tempfile

        class Reader:
            def __init__(self, lines):
                self._file = io.BytesIO(lines)

            def scan(self, stop_at):
                # Pattern matching Babyl.get_bytes: an outer loop whose `break`
                # lands on an empty-jump block threaded onto an inner loop
                # header whose body hoists `self._file.readline`.
                while True:
                    line = self._file.readline()
                    if line == b"*** EOOH ***\n" or not line:
                        break
                chunks = []
                while True:
                    line = self._file.readline()
                    if not line or line == stop_at:
                        break
                    chunks.append(line)
                return b"".join(chunks)

        payload = b"hdr\n*** EOOH ***\nline1\nline2\nEND\n"
        for _ in range(300):
            r = Reader(payload)
            self.assertEqual(r.scan(b"END\n"), b"line1\nline2\n")

        with tempfile.TemporaryDirectory() as tmpdir:
            path = os.path.join(tmpdir, "test.babyl")
            mb = mailbox.Babyl(path)
            try:
                key = mb.add(b"From: a@b\n\nhello\n")
                for _ in range(50):
                    self.assertIn(b"hello", mb.get_bytes(key))
            finally:
                mb.close()

    # ---- Bug #3: PEA cold drain publishes close_w (f_lineno & E.LINE) ----

    def test_pea_drain_del_f_lineno_tuple_list_instance(self):
        seen = []
        armed = False

        class D:
            def __del__(self):
                if armed:
                    fr = sys._getframe(1)
                    seen.append(fr.f_lineno - fr.f_code.co_firstlineno)

        class Pt:
            def __init__(self, a, b):
                self.a = a
                self.b = b

        def f_tuple(box, x, sink, n):
            acc = 0
            for i in range(n):
                acc += i
            a = box[0]; box[0] = None
            p = (x, x + 1)
            a = None
            sink[0] = p[0] + 2
            return acc + p[1]

        def f_list(box, x, sink, n):
            acc = 0
            for i in range(n):
                acc += i
            a = box[0]; box[0] = None
            p = [x, x + 1]
            a = None
            sink[0] = p[0] + 2
            return acc + p[1]

        def f_inst(box, x, sink, n):
            acc = 0
            for i in range(n):
                acc += i
            a = box[0]; box[0] = None
            p = Pt(x, x + 1)
            a = None
            sink[0] = p.a + 2
            return acc + p.b

        d = D()
        sink = [0]
        box = [d]
        for fn in (f_tuple, f_list, f_inst):
            seen.clear()
            for i in range(500):
                box[0] = d
                fn(box, i & 7, sink, 20)
            armed = True
            try:
                res = fn([D()], 7, sink, 20)
            finally:
                armed = False
            self.assertEqual(res, 198)
            self.assertEqual(sink[0], 9)
            self.assertEqual(seen, [6], msg=f"wrong f_lineno in {fn.__name__}")

    def test_pea_drain_del_arms_line_monitoring_tuple_list_instance(self):
        armed = False
        ev = []

        class D:
            def __del__(self):
                if armed:
                    ev.append("DEL")
                    sys.monitoring.set_events(TOOL_ID, E.LINE)

        class Pt:
            def __init__(self, a, b):
                self.a = a
                self.b = b

        def f_tuple(box, x, sink, n):
            acc = 0
            for i in range(n):
                acc += i
            a = box[0]; box[0] = None
            p = (x, x + 1)
            a = None
            sink[0] = p[0] + 2
            return acc + p[1]

        def f_list(box, x, sink, n):
            acc = 0
            for i in range(n):
                acc += i
            a = box[0]; box[0] = None
            p = [x, x + 1]
            a = None
            sink[0] = p[0] + 2
            return acc + p[1]

        def f_inst(box, x, sink, n):
            acc = 0
            for i in range(n):
                acc += i
            a = box[0]; box[0] = None
            p = Pt(x, x + 1)
            a = None
            sink[0] = p.a + 2
            return acc + p.b

        d = D()
        sink = [0]
        box = [None]
        for fn in (f_tuple, f_list, f_inst):
            ev.clear()
            for i in range(500):
                box[0] = d
                fn(box, i & 7, sink, 20)
            with _MonitorHelper(fn.__code__, events_to_register=(E.LINE,)) as mon:
                mon.events = ev
                armed = True
                try:
                    res = fn([D()], 7, sink, 20)
                finally:
                    armed = False
            self.assertEqual(res, 198)
            self.assertEqual(ev, ["DEL", ("L", 7), ("L", 8)],
                             msg=f"dropped LINE event in {fn.__name__}")

    # ---- Bug #4: viter (zip / enumerate / slice / nested) observer fences ----

    def test_viter_zip_observer_fence_line_and_branch_events(self):
        armed = False
        ev = []

        class T:
            def __init__(self, k, arm=False):
                self.k = k
                self.arm = arm

            def __del__(self):
                if armed and self.arm:
                    sys.monitoring.set_events(TOOL_ID, E.LINE | E.BRANCH_LEFT)
                    ev.append(("ARM", self.k))

        def f(a, b, c):
            acc = 0
            for x, y in zip(a, b):
                z = c[y]; c[y] = None; z = None
                if x > 1:
                    acc += x + y
                else:
                    acc += x + 10
            return acc

        t = T(0)
        xs = list(range(8))
        ys = list(range(8))
        for _ in range(2000):
            f(xs, ys, [t] * 8)

        items = [T(i, i == 3) for i in range(8)]
        refs = [weakref.ref(obj) for obj in items]
        with _MonitorHelper(f.__code__,
                            events_to_register=(E.LINE, E.BRANCH_LEFT)) as mon:
            mon.events = ev
            armed = True
            try:
                res = f(xs, ys, items)
            finally:
                armed = False
        items.clear()

        self.assertEqual(res, 75)
        self.assertEqual(ev[:5], [("ARM", 3), ("L", 4), "BL", ("L", 5), ("L", 2)])
        self.assertTrue(all(r() is None for r in refs))

    def test_viter_enumerate_and_slice_observer_fence(self):
        armed = False
        ev = []

        class T:
            def __init__(self, k, arm=False):
                self.k = k
                self.arm = arm

            def __del__(self):
                if armed and self.arm:
                    sys.monitoring.set_events(TOOL_ID, E.LINE | E.BRANCH_LEFT)
                    ev.append(("ARM", self.k))

        def f_enum(a, c, start):
            acc = 0
            for idx, x in enumerate(a, start):
                z = c[x]; c[x] = None; z = None
                if idx > start + 1:
                    acc += idx + x
                else:
                    acc += x
            return acc

        def f_slice(a, c):
            acc = 0
            for x in a[1:7]:
                z = c[x]; c[x] = None; z = None
                if x > 2:
                    acc += x * 2
                else:
                    acc += x
            return acc

        t = T(0)
        xs = list(range(8))
        for _ in range(2000):
            f_enum(xs, [t] * 8, 5)
            f_slice(xs, [t] * 8)

        ev.clear()
        with _MonitorHelper(f_enum.__code__,
                            events_to_register=(E.LINE, E.BRANCH_LEFT)) as mon:
            mon.events = ev
            armed = True
            try:
                r1 = f_enum(xs, [T(i, i == 3) for i in range(8)], 5)
            finally:
                armed = False
        self.assertEqual(r1, sum((5 + i + i if i > 1 else i) for i in range(8)))
        self.assertEqual(ev[:4], [("ARM", 3), ("L", 4), "BL", ("L", 5)])

        ev.clear()
        with _MonitorHelper(f_slice.__code__,
                            events_to_register=(E.LINE, E.BRANCH_LEFT)) as mon:
            mon.events = ev
            armed = True
            try:
                r2 = f_slice(xs, [T(i, i == 4) for i in range(8)])
            finally:
                armed = False
        self.assertEqual(r2, sum((x * 2 if x > 2 else x) for x in xs[1:7]))
        self.assertEqual(ev[:4], [("ARM", 4), ("L", 4), "BL", ("L", 5)])

    def test_viter_zip_with_pea_tuple_and_nested_viter(self):
        armed = False
        ev = []

        class T:
            def __init__(self, k, arm=False):
                self.k = k
                self.arm = arm

            def __del__(self):
                if armed and self.arm:
                    sys.monitoring.set_events(TOOL_ID, E.LINE)
                    ev.append(("ARM", self.k))

        def f_pea_zip(a, b, c, sink):
            acc = 0
            for x, y in zip(a, b):
                p = (x, y + 1)
                z = c[y]; c[y] = None; z = None
                sink[0] = p[0] + p[1]
                acc += sink[0]
            return acc

        def f_nested(a, b, d_seq, c):
            acc = 0
            for x, y in zip(a, b):
                for j, w in enumerate(d_seq):
                    if j == 1:
                        z = c[y]; c[y] = None; z = None
                        acc += x + y + w
            return acc

        t = T(0)
        xs = list(range(6))
        ys = list(range(6))
        ds = [10, 20, 30]
        sink = [0]
        for _ in range(2000):
            f_pea_zip(xs, ys, [t] * 6, sink)
            f_nested(xs, ys, ds, [t] * 6)

        ev.clear()
        with _MonitorHelper(f_pea_zip.__code__, events_to_register=(E.LINE,)) as mon:
            mon.events = ev
            armed = True
            try:
                r1 = f_pea_zip(xs, ys, [T(i, i == 2) for i in range(6)], sink)
            finally:
                armed = False
        self.assertEqual(r1, sum(x + y + 1 for x, y in zip(xs, ys)))
        self.assertEqual(ev[:3], [("ARM", 2), ("L", 5), ("L", 6)])

        ev.clear()
        with _MonitorHelper(f_nested.__code__, events_to_register=(E.LINE,)) as mon:
            mon.events = ev
            armed = True
            try:
                r2 = f_nested(xs, ys, ds, [T(i, i == 2) for i in range(6)])
            finally:
                armed = False
        self.assertEqual(r2, sum(x + y + 20 for x, y in zip(xs, ys)))
        self.assertEqual(ev[:3], [("ARM", 2), ("L", 6), ("L", 3)])

    def test_dead_frame_store_preserves_owned_temp_release_barrier(self):
        # Freshly compiled code (without .pyc constant immortalization) emits
        # own.Dup for mortal string literals in chained assignments like
        # `self.word = word = 'simsalabim'`, then transfers the owned temp from
        # a temp slot into `word` right before overwriting the temp slot.
        # _PyMethodJit_MarkDeadFrameStores must treat owned-SSA consumers as
        # barriers so it never elides the temp-slot release store across the
        # downstream consumer (V66/B3 double-consume).
        src = (
            "class Box:\n"
            "    thetype = frozenset\n"
            "    def setup(self):\n"
            "        self.word = word = 'simsalabim_mortal_const_51'\n"
            "        self.other = 'madagascar_mortal_const_51'\n"
            "        self.letters = 'abcdefghijklmnopqrstuvwxyz_51'\n"
            "        self.s = self.thetype(word)\n"
            "        self.d = dict.fromkeys(word)\n"
        )
        ns = {}
        exec(compile(src, "<iter51_mortal_const>", "exec"), ns)
        Box = ns["Box"]
        for _ in range(100):
            b = Box()
            b.setup()
            self.assertEqual(b.word, "simsalabim_mortal_const_51")
            self.assertEqual(b.other, "madagascar_mortal_const_51")
            self.assertEqual(len(b.s), len(b.d))


if __name__ == "__main__":
    unittest.main()

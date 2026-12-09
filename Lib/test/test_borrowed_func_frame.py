import gc
import sys
import threading
import unittest


class BorrowedFuncFrameTests(unittest.TestCase):
    def _make_unique_func(self, extra_work=None):
        """Return a fresh function whose sole reference is held by the caller."""
        ns = {}
        exec(
            "def f(x, hook=None, kw=0):\n"
            "    y = x + 1 + kw\n"
            "    if hook is not None:\n"
            "        hook(y)\n"
            "    return y\n",
            ns,
        )
        fn = ns["f"]
        ns.clear()
        return fn

    def test_local_exact_call_hot_and_self_overwrite(self):
        def inc(x):
            return x + 1

        def caller(fn, n):
            acc = 0
            for i in range(n):
                acc += fn(i)
            return acc

        for _ in range(300):
            self.assertEqual(caller(inc, 5), 15)

        # Self-overwrite dst == fn_slot (fn = fn(x)) and fn(fn)
        def identity_or_val(x):
            if callable(x):
                return 42
            return x + 1

        def self_overwrite(fn):
            fn = fn(10)
            return fn

        def self_arg(fn):
            return fn(fn)

        for _ in range(300):
            self.assertEqual(self_overwrite(identity_or_val), 11)
            self.assertEqual(self_arg(identity_or_val), 42)

    def test_local_bound_method_and_kwargs_plan(self):
        class Counter:
            def __init__(self, base):
                self.base = base

            def add(self, x):
                return self.base + x

        def call_bound(m, n):
            s = 0
            for i in range(n):
                s += m(i)
            return s

        c = Counter(10)
        bm = c.add
        for _ in range(300):
            self.assertEqual(call_bound(bm, 5), 60)

        def with_defaults(a, b=3, *, scale=2):
            return (a + b) * scale

        def call_kw(fn, n):
            s = 0
            for i in range(n):
                s += fn(i, scale=3)
            return s

        for _ in range(300):
            self.assertEqual(call_kw(with_defaults, 5), 75)

    def test_locals_mutation_drops_sole_func_ref_during_call(self):
        """Mutate caller.f_locals['fn'] = None while fn is running with refcount 1."""
        def caller(do_mutate):
            fn = self._make_unique_func()

            def hook(_y):
                if do_mutate:
                    # Caller frame is 2 levels up: hook -> fn -> caller
                    caller_frame = sys._getframe(2)
                    caller_frame.f_locals["fn"] = None
                    gc.collect()

            return fn(7, hook)

        # Warm up first without mutating so JIT compiles hot fast_entry path
        for _ in range(300):
            self.assertEqual(caller(False), 8)
        for _ in range(50):
            self.assertEqual(caller(True), 8)

    def test_locals_mutation_with_preexisting_frame_object(self):
        """Caller creates PyFrameObject BEFORE calling fn, then callee mutates f_locals."""
        def caller(do_mutate):
            fn = self._make_unique_func()
            my_frame = sys._getframe()

            def hook(_y):
                if do_mutate:
                    my_frame.f_locals["fn"] = None
                    gc.collect()

            return fn(12, hook)

        for _ in range(300):
            self.assertEqual(caller(False), 13)
        for _ in range(50):
            self.assertEqual(caller(True), 13)

    def test_bound_method_locals_mutation_drops_sole_ref(self):
        """Mutate caller.f_locals['m'] = None for a sole-ref bound method."""
        class Box:
            def __init__(self, v):
                self.v = v

        def make_bound():
            ns = {}
            exec(
                "def meth(self, x, hook=None):\n"
                "    if hook is not None:\n"
                "        hook()\n"
                "    return self.v + x\n",
                ns,
            )
            f = ns["meth"]
            ns.clear()
            return f.__get__(Box(100), Box)

        def caller(do_mutate):
            m = make_bound()
            f = sys._getframe()

            def hook():
                if do_mutate:
                    f.f_locals["m"] = None
                    gc.collect()

            return m(5, hook)

        for _ in range(300):
            self.assertEqual(caller(False), 105)
        for _ in range(50):
            self.assertEqual(caller(True), 105)

    def test_exception_and_escaping_traceback(self):
        def make_raiser():
            ns = {}
            exec(
                "def boom(x, fail=False):\n"
                "    if fail:\n"
                "        raise RuntimeError(f'boom:{x}')\n"
                "    return x * 2\n",
                ns,
            )
            fn = ns["boom"]
            ns.clear()
            return fn

        def caller(fail):
            fn = make_raiser()
            return fn(21, fail)

        for _ in range(300):
            self.assertEqual(caller(False), 42)

        saved_tbs = []
        for _ in range(20):
            try:
                caller(True)
            except RuntimeError as exc:
                saved_tbs.append(exc.__traceback__)
        gc.collect()
        for tb in saved_tbs:
            cur = tb
            while cur.tb_next is not None:
                cur = cur.tb_next
            self.assertEqual(cur.tb_frame.f_code.co_name, "boom")
            self.assertIsInstance(cur.tb_frame.f_globals, dict)

    def test_tuple2_fast_return_borrowed_func(self):
        def pair_fn(x, hook=None):
            if hook is not None:
                hook()
            return x + 1, x + 2

        def caller(fn, hook=None):
            a, b = fn(10, hook)
            return a + b

        for _ in range(300):
            self.assertEqual(caller(pair_fn), 23)

        def mut_caller():
            ns = {}
            exec(
                "def p(x, hook=None):\n"
                "    if hook is not None:\n"
                "        hook()\n"
                "    return x + 1, x + 2\n",
                ns,
            )
            fn = ns["p"]
            ns.clear()
            f = sys._getframe()
            a, b = fn(10, lambda: (f.f_locals.__setitem__("fn", None), gc.collect()))
            return a + b

        for _ in range(50):
            self.assertEqual(mut_caller(), 23)

    def test_finalizer_during_callee_retire(self):
        log = []

        class Trigger:
            def __init__(self, target_frame):
                self.target_frame = target_frame

            def __del__(self):
                if self.target_frame is not None:
                    self.target_frame.f_locals["fn"] = None
                    log.append("mutated")

        def caller(arm):
            ns = {}
            exec(
                "def inner(obj):\n"
                "    tmp = obj\n"
                "    return 99\n",
                ns,
            )
            fn = ns["inner"]
            ns.clear()
            f = sys._getframe() if arm else None
            return fn(Trigger(f))

        for _ in range(300):
            self.assertEqual(caller(False), 99)
        for _ in range(20):
            self.assertEqual(caller(True), 99)
        self.assertEqual(len(log), 20)

    def test_deep_recursion_and_gc(self):
        def rec(fn, n):
            if n <= 0:
                gc.collect()
                return 0
            return 1 + fn(fn, n - 1)

        for _ in range(50):
            self.assertEqual(rec(rec, 120), 120)

    def test_sys_settrace_and_monitoring(self):
        def leaf(x):
            return x + 3

        def caller(fn, n):
            total = 0
            for i in range(n):
                total += fn(i)
            return total

        for _ in range(300):
            self.assertEqual(caller(leaf, 5), 25)

        seen = []

        def tracer(frame, event, arg):
            if event == "call" and frame.f_code.co_name == "leaf":
                seen.append(frame.f_locals.get("x"))
            return tracer

        sys.settrace(tracer)
        try:
            self.assertEqual(caller(leaf, 5), 25)
        finally:
            sys.settrace(None)
        self.assertEqual(seen, [0, 1, 2, 3, 4])

        # sys.monitoring parity
        tool_id = sys.monitoring.DEBUGGER_ID
        mon_hits = []
        sys.monitoring.use_tool_id(tool_id, "test_borrowed_func")
        try:
            def on_start(code, offset):
                if code.co_name == "leaf":
                    mon_hits.append(code.co_name)

            sys.monitoring.register_callback(
                tool_id, sys.monitoring.events.PY_START, on_start
            )
            sys.monitoring.set_events(tool_id, sys.monitoring.events.PY_START)
            self.assertEqual(caller(leaf, 4), 18)
        finally:
            sys.monitoring.set_events(tool_id, 0)
            sys.monitoring.register_callback(
                tool_id, sys.monitoring.events.PY_START, None
            )
            sys.monitoring.free_tool_id(tool_id)
        self.assertEqual(len(mon_hits), 4)

    def test_func_code_swap_while_active(self):
        def swap_target(x, hook=None):
            if hook is not None:
                hook()
            return x + 1

        def replacement(x, hook=None):
            return x + 100

        def caller(fn, do_swap):
            def hook():
                if do_swap:
                    fn.__code__ = replacement.__code__
            return fn(5, hook)

        for _ in range(300):
            self.assertEqual(caller(swap_target, False), 6)

        orig_code = swap_target.__code__
        try:
            self.assertEqual(caller(swap_target, True), 6)
            self.assertEqual(caller(swap_target, False), 105)
        finally:
            swap_target.__code__ = orig_code

    def test_generator_caller_borrowed_callee(self):
        def gen_caller(do_mutate):
            fn = self._make_unique_func()
            f = sys._getframe()

            def hook(_y):
                if do_mutate:
                    f.f_locals["fn"] = None
                    gc.collect()

            yield fn(10, hook)
            yield 1

        for _ in range(200):
            self.assertEqual(list(gen_caller(False)), [11, 1])
        for _ in range(30):
            self.assertEqual(list(gen_caller(True)), [11, 1])

    def test_cross_thread_current_frames_and_locals_mutation(self):
        entered = threading.Event()
        release = threading.Event()
        result = []

        def worker():
            fn = self._make_unique_func()

            def hook(_y):
                entered.set()
                release.wait(timeout=5.0)

            for _ in range(200):
                fn(1)
            result.append(fn(40, hook))

        t = threading.Thread(target=worker)
        t.start()
        try:
            self.assertTrue(entered.wait(timeout=5.0))
            frames = sys._current_frames()
            tf = frames.get(t.ident)
            self.assertIsNotNone(tf)
            # Walk down to worker frame and mutate its 'fn' local from main thread
            cur = tf
            while cur is not None and cur.f_code.co_name != "worker":
                cur = cur.f_back
            self.assertIsNotNone(cur)
            cur.f_locals["fn"] = None
            gc.collect()
        finally:
            release.set()
            t.join(timeout=5.0)
        self.assertEqual(result, [41])


if __name__ == "__main__":
    unittest.main()

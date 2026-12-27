"""Regression tests for Track 112A Round-56 PyJIT fixes.

Covers:
1. Python/jit/trace/record.c: _PyTrace_RecordRaise residual unwind past root &
   _PyTrace_RecordExit using saved root_owner (Opus S1).
2. Modules/_elementtree.c: XMLParser strong refs & deferred ParserFree across
   reentrant XMLParser.__init__() during expat callbacks (Opus Bug 2).
3. Python/register_ops/getattr.rop: cold @property / __getattribute__ preserving
   AttributeError.name/.obj context in GetAttr.Generic (Opus Bug 7).
4. Python/register_ops/calls.rop: frame.RecursionBudget check in Call.Generator
   matching Call.PlanGenerator / CallKw.Generator (Opus Bug 9).
5. Python/ir.c: _PyCode_PrelowerCallableGraph BFS traversal, (obj, owner_type)
   visited keying, global class/module/instance probing, weakref.proxy
   unwrapping, and zero-callback invariant (Opus Bug 6 & Neon BUG-03).
6. Modules/_functoolsmodule.c: reduce() args-tuple uniqueness after __del__ /
   PyIter_Next (Opus Bug 8) & bounded lru_cache unpoppable link eviction by
   value identity (Opus Bug 10).
7. Modules/_operator.c: methodcaller keyword-argument TypeError precedence
   matching upstream CPython (Opus Bug 11).
"""

import functools
import gc
import operator
import os
import subprocess
import sys
import tempfile
import types
import unittest
import weakref
import xml.etree.ElementTree as ET
from test import support

try:
    import _testcapi
except ImportError:
    _testcapi = None


class TestTraceRecordRaiseUnwind(unittest.TestCase):
    """Opus S1: residual callee unwinding past recording root must abort cleanly."""

    def test_residual_unwind_past_root_aborts_trace_recording(self):
        script = r"""
def root(k, seq=()):
    if k == 1:
        return 0
    if k == 2:
        raise ValueError
    for i in seq:
        if i == 1:
            root(1)
        else:
            root(2)

victims = []
for pad in range(0, 15):
    lines = ["def victim():"]
    for p in range(pad):
        lines.append(f"    p{p} = {p}")
    lines.append("    s = 0")
    lines.append("    for j in range(10):")
    lines.append("        a = 1; b = 2; c = 3; d = 4; e = 5")
    lines.append("        s += j + a + b + c + d + e")
    lines.append("    return s")
    ns = {}
    exec("\n".join(lines), ns)
    victims.append(ns["victim"])

def caller(args):
    seq, v = args
    try:
        root(0, seq)
    except ValueError:
        return v()
    return 0

list(map(caller, [((1, 1, 1, 1, 1, 1), victims[0])] * 200))
total = 0
for v in victims:
    total += sum(map(caller, [((1, 1, 2), v)] * 50))
expected = 15 * 50 * sum(j + 15 for j in range(10))
assert total == expected, (total, expected)
print("OK", total)
"""
        with tempfile.TemporaryDirectory() as logdir:
            env = os.environ.copy()
            env["PYTHON_JIT"] = "on"
            env["PYTHON_TRACE"] = "always"
            env["PYTHON_TRACE_LOG"] = logdir
            proc = subprocess.run(
                [sys.executable, "-c", script],
                env=env,
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("OK", proc.stdout)

            # Every side-trace log recorded for `root` that encountered the
            # residual unwind must abort cleanly with `status raise` and never
            # splice `victim` entries into `root`'s code c0 log.
            saw_side_raise = False
            for fname in os.listdir(logdir):
                text = open(os.path.join(logdir, fname), encoding="utf-8").read()
                if "side parent" in text and " root " in text:
                    self.assertNotIn(" victim ", text, text)
                    if "status raise" in text:
                        self.assertNotIn(" residual\n", text, text)
                        saw_side_raise = True
            self.assertTrue(saw_side_raise)

    def test_residual_unwind_method_jit_victim_stitch(self):
        script = r"""
def root(k, seq=()):
    if k == 1:
        return 0
    if k == 2:
        raise ValueError
    for i in seq:
        if i == 1:
            root(1)
        else:
            root(2)

def victim(flag):
    a = 1; b = 2; c = 3; d = 4; e = 5; f = 6; g = 7; h = 8
    s = 0
    for j in range(50):
        if flag:
            s += j + a + b + c + d + e + f + g + h
        else:
            s -= j
    return s

for i in range(2000):
    victim(i & 1)

def caller(seq):
    try:
        root(0, seq)
    except ValueError:
        return victim(1)
    return 0

list(map(caller, [(1, 1, 1, 1, 1, 1)] * 200))
res = sum(map(caller, [(1, 1, 2)] * 300))
expected = 300 * sum(j + 36 for j in range(50))
assert res == expected, (res, expected)
print("OK", res)
"""
        env = os.environ.copy()
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "always"
        proc = subprocess.run(
            [sys.executable, "-c", script],
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("OK", proc.stdout)

    def test_exception_caught_inside_residual_callee_preserved(self):
        def inner(n):
            if n > 0:
                return inner(n - 1)
            try:
                raise KeyError("handled inside residual")
            except KeyError:
                return 7

        def loop(n):
            acc = 0
            for _ in range(n):
                acc += inner(2)
            return acc

        self.assertEqual(loop(500), 3500)

    def test_generator_trace_exit_owner(self):
        def gen(n):
            for i in range(n):
                yield i * 2

        total = 0
        for _ in range(50):
            total += sum(gen(20))
        self.assertEqual(total, 50 * sum(i * 2 for i in range(20)))


class TestElementTreeReinitSafety(unittest.TestCase):
    """Opus Bug 2: XMLParser.__init__ inside expat callbacks must not UAF."""

    def test_reinit_inside_treebuilder_element_factory(self):
        parser = None
        fired = False

        def evil_factory(tag, attrib):
            nonlocal fired
            if not fired:
                fired = True
                parser.__init__()
                # Spray freed heap chunks to expose any dangling TreeBuilder/XML_Parser
                _ = [bytearray(128) for _ in range(200)]
            return ET.Element(tag, attrib)

        tb = ET.TreeBuilder(element_factory=evil_factory)
        parser = ET.XMLParser(target=tb)
        del tb
        # Matching upstream CPython: re-init replaces target mid-parse so the
        # active expat parser delivers <b> after <a> closed on the fresh
        # TreeBuilder, raising ParseError cleanly instead of UAF / SIGSEGV.
        with self.assertRaises(ET.ParseError):
            parser.feed("<r><a x='1'>text</a><b>more</b></r>")
        self.assertTrue(fired)
        # Re-initializing again yields a clean usable parser.
        parser.__init__()
        parser.feed("<ok/>")
        root = parser.close()
        self.assertEqual(root.tag, "ok")

    def test_reinit_inside_custom_target_callbacks(self):
        for trigger in (
            "start", "end", "data", "comment", "pi",
            "start_ns", "end_ns", "doctype", "close",
        ):
            with self.subTest(trigger=trigger):
                parser = None
                fired = False

                class ReinitTarget:
                    def _maybe_reinit(self, which):
                        nonlocal fired
                        if which == trigger and not fired:
                            fired = True
                            parser.__init__()
                            _ = [bytearray(128) for _ in range(100)]

                    def start(self, tag, attrib):
                        self._maybe_reinit("start")
                        return tag

                    def end(self, tag):
                        self._maybe_reinit("end")
                        return tag

                    def data(self, data):
                        self._maybe_reinit("data")

                    def comment(self, text):
                        self._maybe_reinit("comment")
                        return text

                    def pi(self, target, data):
                        self._maybe_reinit("pi")
                        return (target, data)

                    def start_ns(self, prefix, uri):
                        self._maybe_reinit("start_ns")
                        return (prefix, uri)

                    def end_ns(self, prefix):
                        self._maybe_reinit("end_ns")
                        return prefix

                    def doctype(self, name, pubid, system):
                        self._maybe_reinit("doctype")

                    def close(self):
                        self._maybe_reinit("close")
                        return "closed"

                t = ReinitTarget()
                parser = ET.XMLParser(target=t)
                del t
                xml = (
                    "<!DOCTYPE r>"
                    "<r xmlns:p='urn:test'><!--c--><?pi d?>hello<p:a/>tail</r>"
                )
                try:
                    parser.feed(xml)
                    parser.close()
                except (ET.ParseError, IndexError):
                    pass
                self.assertTrue(fired)
                parser.__init__()
                parser.feed("<ok/>")
                self.assertEqual(parser.close().tag, "ok")

    def test_reinit_inside_events_append(self):
        parser = None
        fired = False

        class EvilEvents(list):
            def append(self, item):
                nonlocal fired
                super().append(item)
                if not fired:
                    fired = True
                    parser.__init__()
                    _ = [bytearray(128) for _ in range(100)]

        events = EvilEvents()
        parser = ET.XMLParser()
        parser._setevents(events, ["start", "end"])
        try:
            parser.feed("<r><a/><b/></r>")
        except (ET.ParseError, IndexError):
            pass
        self.assertTrue(fired)
        self.assertGreaterEqual(len(events), 1)

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_reinit_oom_during_parse_atomic(self):
        parser = None
        oom_hits = 0

        for n in range(15):
            fired = False

            def factory(tag, attrib):
                nonlocal fired, oom_hits
                if not fired:
                    fired = True
                    _testcapi.set_nomemory(n, n + 1)
                    try:
                        parser.__init__()
                    except MemoryError:
                        oom_hits += 1
                    finally:
                        _testcapi.remove_mem_hooks()
                return ET.Element(tag, attrib)

            tb = ET.TreeBuilder(element_factory=factory)
            parser = ET.XMLParser(target=tb)
            del tb
            try:
                parser.feed("<r><a/><b>t</b></r>")
            except (ET.ParseError, IndexError):
                pass
        self.assertGreater(oom_hits, 0)


class TestGetAttrErrorContext(unittest.TestCase):
    """Opus Bug 7: cold @property / __getattribute__ must attach AttributeError ctx."""

    def test_cold_property_and_getattribute_attach_context(self):
        class P:
            @property
            def x(self):
                raise AttributeError("boom")

        class G:
            def __getattribute__(self, name):
                raise AttributeError("boom")

        # Fresh functions per test run so the GetAttr sites are cold.
        ns = {}
        exec("def load_p(o): return o.x\ndef load_g(o): return o.x\n", ns)

        p, g = P(), G()
        with self.assertRaises(AttributeError) as cmp_:
            ns["load_p"](p)
        self.assertEqual(cmp_.exception.name, "x")
        self.assertIs(cmp_.exception.obj, p)

        with self.assertRaises(AttributeError) as cmg:
            ns["load_g"](g)
        self.assertEqual(cmg.exception.name, "x")
        self.assertIs(cmg.exception.obj, g)

    def test_cold_property_preserves_explicit_context(self):
        sentinel = object()

        class P:
            @property
            def x(self):
                raise AttributeError("custom", name="other", obj=sentinel)

        ns = {}
        exec("def load_p(o): return o.x\n", ns)
        with self.assertRaises(AttributeError) as cm:
            ns["load_p"](P())
        self.assertEqual(cm.exception.name, "other")
        self.assertIs(cm.exception.obj, sentinel)


class TestCallGeneratorRecursionCheck(unittest.TestCase):
    """Opus Bug 9: Call.Generator must enforce frame.RecursionBudget."""

    def test_generator_call_depth_matches_upstream(self):
        old_limit = sys.getrecursionlimit()
        sys.setrecursionlimit(200)
        try:
            def g(x):
                yield x

            def g_kw(x, y=1):
                yield x + y

            def a(n):
                return a(n - 1) if n else g(1)

            def a_kw(n):
                return a_kw(n - 1) if n else g_kw(1, y=2)

            def b(n):
                return b(n - 1) if n else 1

            # Warm to specialize Call.Generator and CallKw.Generator.
            for _ in range(2000):
                a(1)
                a_kw(1)
                b(1)

            def deepest(fn):
                n = 0
                while True:
                    try:
                        fn(n)
                    except RecursionError:
                        return n
                    n += 1

            self.assertEqual(deepest(b) - deepest(a), 1)
            self.assertEqual(deepest(b) - deepest(a_kw), 1)
        finally:
            sys.setrecursionlimit(old_limit)


@unittest.skipIf(_testcapi is None, "requires _testcapi")
class TestPrelowerCallableGraphOOM(unittest.TestCase):
    """Opus Bug 6 & Neon BUG-03: _PyCode_PrelowerCallableGraph completeness."""

    def _run_del_under_oom(self, cls, ran):
        obj = cls()
        ran[0] = False
        _testcapi.set_nomemory(0)
        try:
            del obj
        finally:
            _testcapi.remove_mem_hooks()
        return ran[0]

    def test_global_class_module_instance_probing_under_oom(self):
        ran = [False]

        # 1. Global class staticmethod/classmethod: Registry.release()
        ns_cls = {"ran": ran}
        exec(
            "class Registry:\n"
            "    @staticmethod\n"
            "    def release(): ran[0] = True\n"
            "class A2:\n"
            "    def __del__(self): Registry.release()\n",
            ns_cls,
        )
        self.assertTrue(self._run_del_under_oom(ns_cls["A2"], ran))

        # 2. Global module attribute: helper_mod.cleanup()
        mod = types.ModuleType("iter112_oom_helper_mod")
        exec("def cleanup(): ran[0] = True\n", {"ran": ran, "__builtins__": __builtins__}, mod.__dict__)
        ns_mod = {"helper_mod": mod}
        exec(
            "class AMod:\n"
            "    def __del__(self): helper_mod.cleanup()\n",
            ns_mod,
        )
        self.assertTrue(self._run_del_under_oom(ns_mod["AMod"], ran))

        # 3. Global heap-type instance method & inline attribute
        ns_inst = {"ran": ran}
        exec(
            "class Holder:\n"
            "    def cleanup(self): ran[0] = True\n"
            "holder = Holder()\n"
            "class AInst:\n"
            "    def __del__(self): holder.cleanup()\n",
            ns_inst,
        )
        self.assertTrue(self._run_del_under_oom(ns_inst["AInst"], ran))

    def test_visited_keyed_by_obj_and_owner_type(self):
        ran = [False]
        ns = {"ran": ran, "DEBUG": False}
        exec(
            "class Base3:\n"
            "    def close(self): self._impl()\n"
            "class Other3(Base3):\n"
            "    def __init__(self): self.close()\n"
            "    def _impl(self): pass\n"
            "class Sub3(Base3):\n"
            "    def _impl(self): ran[0] = True\n"
            "    def __del__(self):\n"
            "        if DEBUG: Other3()\n"
            "        self.close()\n",
            ns,
        )
        self.assertTrue(self._run_del_under_oom(ns["Sub3"], ran))

    def test_bfs_lowers_direct_callees_before_deep_cold_branch(self):
        ran = [False]
        ns = {"ran": ran, "DEBUG": False}
        code = []
        for i in range(150):
            code.append(f"def h{i}(): pass")
        code.append("def big():")
        for i in range(150):
            code.append(f"    h{i}()")
        code.extend([
            "class A4:",
            "    def close(self): ran[0] = True",
            "    def __del__(self):",
            "        if DEBUG: big()",
            "        self.close()",
        ])
        exec("\n".join(code), ns)
        self.assertTrue(self._run_del_under_oom(ns["A4"], ran))

    def test_weakref_proxy_callbacks_prelowered_under_oom(self):
        class Box:
            pass

        ran = [0, 0, 0]

        ns1 = {"ran": ran}
        exec("def fn1(x):\n ran[0] += x\n", ns1)
        px1 = weakref.proxy(ns1["fn1"])
        b1 = Box()
        weakref.finalize(b1, px1, 1)

        ns2 = {"ran": ran}
        exec("def fn2(r):\n ran[1] += 1\n", ns2)
        px2 = weakref.proxy(ns2["fn2"])
        b2 = Box()
        r2 = weakref.ref(b2, px2)

        ns3 = {"ran": ran}
        exec("def fn3():\n ran[2] += 1\n", ns3)
        px3 = weakref.proxy(ns3["fn3"])

        class HasDel:
            cb = staticmethod(px3)

            def __del__(self):
                self.cb()

        b3 = HasDel()

        _testcapi.set_nomemory(0, 100)
        try:
            del b1, b2, b3
        finally:
            _testcapi.remove_mem_hooks()

        del r2
        self.assertEqual(ran, [1, 1, 1])

    def test_zero_eq_callbacks_invariant_preserved(self):
        ns = {}
        exec(
            "def cb(r):\n helper\n" + "".join(f" n{i}\n" for i in range(40)),
            ns,
        )
        called = []

        class EvilKey:
            def __hash__(self):
                return hash("helper")

            def __eq__(self, other):
                called.append(other)
                return False

        ns[EvilKey()] = None

        class Obj:
            pass

        o = Obj()
        r = weakref.ref(o, ns["cb"])
        self.assertEqual(called, [])
        del r


class TestFunctoolsReduceAndLruCache(unittest.TestCase):
    """Opus Bug 8 (reduce) and Opus Bug 10 (bounded lru_cache)."""

    def test_reduce_del_makes_args_shared(self):
        held = []

        class GrabOnDel:
            def __init__(self, v):
                self.v = v

            def __del__(self):
                held.append(gc.get_objects())

        def gen():
            yield GrabOnDel(1)
            yield 2
            yield 3

        def step(a, b):
            return (a.v if isinstance(a, GrabOnDel) else a) + b

        res = functools.reduce(step, gen())
        self.assertEqual(res, 6)
        held.clear()

    def test_reduce_iterator_makes_args_shared(self):
        held = []

        def gen():
            yield 1
            yield 2
            held.append(gc.get_objects())
            yield 3
            yield 4

        res = functools.reduce(lambda a, b: a + b, gen())
        self.assertEqual(res, 10)
        held.clear()

    def _run_lru_unpoppable_link_test(self, invoke):
        script = []
        calls = []

        class K:
            def __hash__(self):
                return 1

            def __eq__(self, other):
                action = script.pop(0) if script else False
                if action == "reenter":
                    invoke(f, 99)
                    return True
                return False

        @functools.lru_cache(maxsize=2)
        def f(x):
            calls.append(x)
            return x * 10 if isinstance(x, int) else 0

        a, b = K(), K()
        invoke(f, a)
        script[:] = [False, False, "reenter"]
        invoke(f, b)
        self.assertEqual(script, [])

        invoke(f, 100)
        for _ in range(5):
            self.assertEqual(invoke(f, 101), 1010)
        self.assertEqual(calls.count(101), 1)
        self.assertEqual(f.cache_info().currsize, 2)

    def test_lru_cache_unpoppable_link_vectorcall(self):
        self._run_lru_unpoppable_link_test(lambda fn, x: fn(x))

    def test_lru_cache_unpoppable_link_tp_call(self):
        self._run_lru_unpoppable_link_test(lambda fn, x: fn.__call__(*(x,)))


class TestMethodcallerErrorOrder(unittest.TestCase):
    """Opus Bug 11 & R57 Bug 8: methodcaller TypeError precedence matches upstream."""

    def test_methodcaller_kwargs_error_precedence(self):
        small = operator.methodcaller("f")
        large = operator.methodcaller("f", 1, 2, 3, 4, 5, 6, 7, 8)

        # tp_call (small.__call__ and large(...) with >= _METHODCALLER_MAX_ARGS)
        # checks keyword args before positional count, matching upstream.
        for call in (
            lambda: small.__call__(1, 2, k=1),
            lambda: small.__call__(k=1),
            lambda: small(1, k=1),
            lambda: large(1, 2, k=1),
            lambda: large.__call__(1, 2, k=1),
            lambda: large(k=1),
        ):
            with self.assertRaises(TypeError) as cm:
                call()
            self.assertEqual(
                str(cm.exception),
                "methodcaller() takes no keyword arguments",
            )

        # Small vectorcall checks positional count before keyword args,
        # matching upstream methodcaller_vectorcall.
        with self.assertRaises(TypeError) as cm:
            small(k=1)
        self.assertEqual(str(cm.exception), "methodcaller expected 1 argument, got 0")

        with self.assertRaises(TypeError) as cm:
            small(1, 2, k=1)
        self.assertEqual(str(cm.exception), "methodcaller expected 1 argument, got 2")

        with self.assertRaisesRegex(TypeError, "expected 1 argument"):
            small()
        with self.assertRaisesRegex(TypeError, "expected 1 argument"):
            small(1, 2)
        with self.assertRaisesRegex(TypeError, "expected 1 argument"):
            large(1, 2)


if __name__ == "__main__":
    unittest.main()

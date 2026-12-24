"""Iter 59A regression and structural contract tests.

Covers:
1. Universal .rop publish-after-close parity and rop_check.py static proof
   (including entry(...) arms and StoreElim whitelist synchronization).
2. RegCFG StoreElim soundness for call-shaped ops (globals, cells,
   @property/__getattr__/PEP 562 callables, CallKw).
3. GetItem specialized arms & GetAttr non-framed/property/getattribute arms.
4. Trace template HOME_TAKE declared retire order (SliceRead/SliceWrite).
5. Trace-JIT fixes and static hardening:
   - enumerate en_result ob_hash invalidation on in-place refill
   - enumerate_iter_is_unescaped_temp builtin verification + monkey-patch guard
   - residual call pre-publish close of spent temp operands
   - sunk tuple reverse (tuple_dealloc) element close order
   - peeled-trace owned-slot multi-load tracking & forwarded List.items
"""

import gc
import importlib.util
import os
from pathlib import Path
import re
import sys
import textwrap
import types
import unittest

from test._pyjit_worker import WorkerPool
from test.test_jit._support import AVAILABLE


REPO_ROOT = Path(__file__).resolve().parents[3]
_WORKERS = WorkerPool()


def tearDownModule():
    _WORKERS.close_all()


def _load_rop_check():
    from test import test_tools
    test_tools.skip_if_missing("cases_generator")
    with test_tools.imports_under_tool("cases_generator"):
        import rop_check
    return rop_check


def _run_mode(source, xopt, env):
    worker_env = dict(env or {})
    if xopt.startswith("jit="):
        worker_env["PYTHON_JIT"] = xopt.split("=", 1)[1]
    worker = _WORKERS.get(worker_env, extra_args=("-X", xopt))
    lines, _ = worker.run(textwrap.dedent(source))
    return "\n".join(lines) + ("\n" if lines else "")


def _check_all_modes(testcase, source, modes=None):
    expected = _run_mode(source, "jit=off", {"PYTHON_TRACE": "off"})
    if modes is None:
        modes = (
            ("jit=on", {"PYTHON_TRACE": "on"}),
            ("jit=always", {"PYTHON_TRACE": "off"}),
            ("jit=always", {"PYTHON_TRACE": "on"}),
            ("jit=off", {"PYTHON_TRACE": "always"}),
            ("jit=off", {"PYTHON_TRACE": "deopt"}),
        )
    for xopt, env in modes:
        with testcase.subTest(xopt=xopt, env=env):
            got = _run_mode(source, xopt, env)
            testcase.assertEqual(got, expected)
    return expected


class TestRopCheckContract(unittest.TestCase):

    def test_rop_check_zero_diagnostics(self):
        rop_check = _load_rop_check()
        program = rop_check.load(rop_check.source_files())
        self.assertEqual(program.diagnostics, ())

    def test_store_elim_whitelist_matches_rop_check(self):
        rop_check = _load_rop_check()
        passes_c = (REPO_ROOT / "Python" / "regcfg" / "passes.c").read_text()
        m = re.search(
            r"store_elim_inputs_safe\([^)]*\)\s*\{\s*if\s*\((.*?)\)\s*\{",
            passes_c,
            re.DOTALL,
        )
        self.assertIsNotNone(m, "could not find store_elim_inputs_safe() whitelist")
        c_opcodes = frozenset(re.findall(r"ROP_OP_([A-Za-z0-9_]+)", m.group(1)))
        self.assertEqual(c_opcodes, rop_check.STORE_ELIM_RETIRE_SAFE_OPCODES)

    def test_publish_retire_parity_checks_entry_arms(self):
        from test.test_rop_generator._support import edited_diagnostics

        # Removing pre-publish close from entry(...) arms in GetItem and
        # GetAttr must be caught by check_publish_retire_parity.
        cases = (
            (
                "items.rop",
                "GetItem.ListIndex",
                "  %tk = own.Take key : O\n"
                "  %to = own.Take obj : O\n"
                "  own.Close %tk\n"
                "  own.Close %to\n"
                "  frame.Publish {dst = %result} retire [spent key, spent obj, old dst] at py.GetItem.Done",
                "  frame.Publish {dst = %result} retire [spent key, spent obj, old dst] at py.GetItem.Done",
            ),
            (
                "getattr.rop",
                "GetAttr.Instance",
                "  %result = own.Dup %unwrap : O\n"
                "  %to = own.Take obj : O\n"
                "  own.Close %to\n"
                "  frame.Publish {dst = %result} retire [spent obj, old dst] at py.GetAttr.Done",
                "  %result = own.Dup %unwrap : O\n"
                "  frame.Publish {dst = %result} retire [spent obj, old dst] at py.GetAttr.Done",
            ),
        )
        for filename, arm_name, old, new in cases:
            with self.subTest(arm=arm_name):
                msgs = edited_diagnostics(filename, old, new)
                self.assertTrue(
                    any("publish-retire parity" in msg and arm_name in msg
                        for msg in msgs),
                    f"expected publish-retire parity error for {arm_name}, got {msgs}",
                )


class TestPublishAfterCloseAndStoreElim(unittest.TestCase):

    def test_getitem_specialized_publish_after_close(self):
        # Covers Opus #3 / Neon #4: ListIndex, TupleIndex, Dict (hit & slow),
        # and ListSlice must retire spent key/container before publishing dst.
        source = """
            events = []

            class Old:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    events.append(("old", self.tag))

            class SubList(list):
                def __init__(self, items, tag):
                    super().__init__(items)
                    self.tag = tag
                def __del__(self):
                    events.append(("list", self.tag))

            class SubTuple(tuple):
                def __new__(cls, items, tag):
                    self = super().__new__(cls, items)
                    self.tag = tag
                    return self
                def __del__(self):
                    events.append(("tuple", self.tag))

            class SubDict(dict):
                def __init__(self, d, tag):
                    super().__init__(d)
                    self.tag = tag
                def __del__(self):
                    events.append(("dict", self.tag))

            class Key(str):
                def __new__(cls, s, tag):
                    self = super().__new__(cls, s)
                    self.tag = tag
                    return self
                def __del__(self):
                    events.append(("key", self.tag))

            class MissingDict(dict):
                def __init__(self, tag):
                    super().__init__()
                    self.tag = tag
                def __missing__(self, k):
                    return "missing:" + str(k)
                def __del__(self):
                    events.append(("mdict", self.tag))

            def run_list_index():
                x = None
                for i in range(60):
                    x = Old(i)
                    x = SubList([10, 20], i)[0]
                return x

            def run_tuple_index():
                x = None
                for i in range(60):
                    x = Old(i)
                    x = SubTuple((10, 20), i)[1]
                return x

            def run_dict_hit():
                x = None
                for i in range(60):
                    x = Old(i)
                    x = SubDict({"a": 42}, i)[Key("a", i)]
                return x

            def run_dict_slow():
                x = None
                for i in range(60):
                    x = Old(i)
                    x = MissingDict(i)[Key("z", i)]
                return x

            def run_list_slice():
                x = None
                for i in range(60):
                    x = Old(i)
                    x = SubList([1, 2, 3], i)[slice(0, 2)]
                return x

            for fn in (run_list_index, run_tuple_index, run_dict_hit,
                       run_dict_slow, run_list_slice):
                events.clear()
                res = fn()
                print(fn.__name__, res, events[:6], events[-6:])
        """
        out = _check_all_modes(self, source)
        self.assertIn("('list', 0), ('old', 0)", out)
        self.assertIn("('tuple', 0), ('old', 0)", out)
        self.assertIn("('key', 0), ('dict', 0), ('old', 0)", out)
        self.assertIn("('key', 0), ('mdict', 0), ('old', 0)", out)

    def test_getattr_specialized_publish_after_close(self):
        # Covers Opus #4 / Neon #5 across Instance, Shape/PolyInstance,
        # ValueSlot (__slots__), Class, NonDescriptorNoDict, and Generic.
        source = """
            events = []

            class Old:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    events.append(("old", self.tag))

            class Inst:
                def __init__(self, tag):
                    self.tag = tag
                    self.x = tag + 1
                def __del__(self):
                    events.append(("inst", self.tag))

            class Slotted:
                __slots__ = ("tag", "x")
                def __init__(self, tag):
                    self.tag = tag
                    self.x = tag + 2
                def __del__(self):
                    events.append(("slot", self.tag))

            class PolyA:
                def __init__(self, tag):
                    self.tag = tag
                    self.x = tag + 3
                def __del__(self):
                    events.append(("polyA", self.tag))

            class PolyB:
                def __init__(self, tag):
                    self.a = 0
                    self.tag = tag
                    self.x = tag + 4
                def __del__(self):
                    events.append(("polyB", self.tag))

            class WithGetAttr:
                def __init__(self, tag):
                    self.tag = tag
                def __getattr__(self, name):
                    return self.tag + 5
                def __del__(self):
                    events.append(("ga", self.tag))

            class NoDictSub(int):
                x = 99
                def __del__(self):
                    events.append(("nodict", int(self)))

            def run_all():
                x = None
                for i in range(60):
                    x = Old(("inst", i))
                    x = Inst(i).x
                for i in range(60):
                    x = Old(("slot", i))
                    x = Slotted(i).x
                for i in range(60):
                    x = Old(("poly", i))
                    x = (PolyA(i) if i % 2 == 0 else PolyB(i)).x
                for i in range(60):
                    x = Old(("ga", i))
                    x = WithGetAttr(i).missing
                for i in range(60):
                    x = Old(("nd", i))
                    x = NoDictSub(i).x
                return x

            res = run_all()
            print(res, len(events), events[:4], events[-4:])
        """
        out = _check_all_modes(self, source)
        self.assertIn("('inst', 0), ('old', ('inst', 0))", out)

    def test_getattr_property_and_getattribute_teardown_order(self):
        # Covers Neon #15: GetAttr.Property and GetAttr.GetattributeOverridden
        # retire callee locals before spent receiver before old dst.
        source = """
            events = []

            class Tag:
                def __init__(self, label):
                    self.label = label
                def __del__(self):
                    events.append(self.label)

            class PropObj:
                def __init__(self, i):
                    self.i = i
                @property
                def val(self):
                    local = Tag(f"prop_local_{self.i}")
                    return self.i
                def __del__(self):
                    events.append(f"prop_recv_{self.i}")

            class CustomGA:
                def __init__(self, i):
                    object.__setattr__(self, "i", i)
                def __getattribute__(self, name):
                    if name == "val":
                        i = object.__getattribute__(self, "i")
                        local = Tag(f"ga_local_{i}")
                        return i
                    return object.__getattribute__(self, name)
                def __del__(self):
                    events.append(f"ga_recv_{object.__getattribute__(self, 'i')}")

            def run():
                r = None
                for i in range(40):
                    r = Tag(f"prop_old_{i}")
                    r = PropObj(i).val
                for i in range(40):
                    r = Tag(f"ga_old_{i}")
                    r = CustomGA(i).val
                return r

            run()
            print(events[:6], events[-6:])
        """
        # Test interpreter and trace modes (Method JIT MJ_INL_PROPERTY is
        # updated in lockstep by Track 59B).
        out = _check_all_modes(
            self,
            source,
            modes=(
                ("jit=off", {"PYTHON_TRACE": "always"}),
                ("jit=off", {"PYTHON_TRACE": "deopt"}),
            ),
        )
        self.assertIn("'prop_local_0', 'prop_recv_0', 'prop_old_0'", out)
        self.assertIn("'ga_local_39', 'ga_recv_39', 'ga_old_39'", out)

    def test_store_elim_call_shaped_soundness(self):
        # Covers Opus #5 / Neon #6: global/cell callable rebinding during
        # __call__, @property / __getattr__ / PEP 562 dying callables, CallKw.
        source = """
            import types
            events = []

            class Old:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    events.append(("old", self.tag))

            class RebindGlobal:
                def __init__(self, tag):
                    self.tag = tag
                def __call__(self, x=0):
                    global g_fn
                    g_fn = None
                    return x + 1
                def __del__(self):
                    events.append(("g_fn", self.tag))

            g_fn = None

            def test_global_call():
                global g_fn
                r = None
                for i in range(50):
                    g_fn = RebindGlobal(i)
                    r = Old(("g", i))
                    r = g_fn(i)
                return r

            def test_global_call_kw():
                global g_fn
                r = None
                for i in range(50):
                    g_fn = RebindGlobal(i)
                    r = Old(("gkw", i))
                    r = g_fn(x=i)
                return r

            def test_cell_call():
                c_fn = None
                class RebindCell:
                    def __init__(self, tag):
                        self.tag = tag
                    def __call__(self, x):
                        nonlocal c_fn
                        c_fn = None
                        return x + 1
                    def __del__(self):
                        events.append(("c_fn", self.tag))

                r = None
                for i in range(50):
                    c_fn = RebindCell(i)
                    r = Old(("c", i))
                    r = c_fn(i)
                return r

            class DyingCallable:
                def __init__(self, tag):
                    self.tag = tag
                def __call__(self, x):
                    return x + 2
                def __del__(self):
                    events.append(("dc", self.tag))

            class PropHost:
                @property
                def f(self):
                    return DyingCallable("prop")

            class GetAttrHost:
                def __getattr__(self, name):
                    return DyingCallable("ga")

            mod = types.ModuleType("dyn_mod")
            mod.__getattr__ = lambda name: DyingCallable("pep562")

            def test_attr_callables():
                h1 = PropHost()
                h2 = GetAttrHost()
                r = None
                for i in range(50):
                    r = Old(("prop", i))
                    r = h1.f(i)
                    r = Old(("ga", i))
                    r = h2.f(i)
                    r = Old(("pep562", i))
                    r = mod.f(i)
                return r

            for fn in (test_global_call, test_global_call_kw,
                       test_cell_call, test_attr_callables):
                events.clear()
                fn()
                print(fn.__name__, events[:4], events[-4:])
        """
        out = _check_all_modes(self, source)
        self.assertIn("('g_fn', 0), ('old', ('g', 0))", out)
        self.assertIn("('g_fn', 0), ('old', ('gkw', 0))", out)
        self.assertIn("('c_fn', 0), ('old', ('c', 0))", out)
        self.assertIn("('dc', 'prop'), ('old', ('prop', 0))", out)
        self.assertIn("('dc', 'ga'), ('old', ('ga', 0))", out)
        self.assertIn("('dc', 'pep562'), ('old', ('pep562', 49))", out)


class TestTraceJitFixesAndHardening(unittest.TestCase):

    def test_trace_home_take_declared_retire_order(self):
        # Covers Neon #9: HOME_TAKE preserves declared retire [...] order on
        # SliceRead and SliceWrite under Trace side-exit / deopt.
        source = """
            events = []

            class Idx:
                def __init__(self, val, tag):
                    self.val = val
                    self.tag = tag
                def __index__(self):
                    return self.val
                def __del__(self):
                    events.append(self.tag)

            class MyList(list):
                def __init__(self, items, tag):
                    super().__init__(items)
                    self.tag = tag
                def __del__(self):
                    events.append(self.tag)

            def run_read():
                out = None
                for i in range(60):
                    out = MyList([1, 2, 3, 4], f"obj_{i}")[
                        Idx(1, f"start_{i}"):Idx(3, f"stop_{i}")
                    ]
                return out

            def run_write():
                for i in range(60):
                    MyList([1, 2, 3, 4], f"wobj_{i}")[
                        Idx(1, f"wstart_{i}"):Idx(3, f"wstop_{i}")
                    ] = MyList([9], f"wval_{i}")

            events.clear()
            run_read()
            print("read", events[:6], events[-6:])
            events.clear()
            run_write()
            print("write", events[:8], events[-8:])
        """
        _check_all_modes(self, source)

    def test_trace_enumerate_result_ob_hash_invalidation(self):
        # Covers Opus #2: in-place refill of enumerate's en_result tuple must
        # reset PyTupleObject.ob_hash to -1 when the tuple was hashed mid-loop.
        # Keep only a reference to `e` (not `en_result`) during iterations so
        # `en_result` stays at rc==1 and is reused in place.
        source = """
            import gc

            def get_pair(e):
                for ref in gc.get_referents(e):
                    if isinstance(ref, tuple) and len(ref) == 2:
                        return ref
                raise AssertionError("missing en_result")

            def run():
                xs = [10, 20, 30, 40, 50] * 20
                e = enumerate(xs)
                # Prime ob_hash on en_result before the loop (then drop our ref
                # so en_result has rc==1 when the loop runs).
                h0 = hash(get_pair(e))
                bad = 0
                for i, x in e:
                    if i == 10:
                        _ = hash(get_pair(e))
                    if i > 10 and i % 17 == 0:
                        p = get_pair(e)
                        if hash(p) != hash((i, x)):
                            bad += 1
                        del p
                p_end = get_pair(e)
                return bad, p_end == (len(xs) - 1, xs[-1]), hash(p_end) == hash((len(xs) - 1, xs[-1]))

            print(run())
        """
        out = _check_all_modes(self, source)
        self.assertEqual(out.strip(), "(0, True, True)")

    def test_trace_enumerate_unescaped_call_requires_builtin(self):
        # Covers Neon #7: user helper returning an escaped enumerate object,
        # AND post-compile monkey-patching of globals()['enumerate'].
        # Save `e` (not `en_result`) so `en_result` stays rc==1 during the loop
        # and must be kept in sync at loop exit.
        source = """
            import gc

            saved = []

            def get_pair(e):
                for ref in gc.get_referents(e):
                    if isinstance(ref, tuple) and len(ref) == 2:
                        return ref
                raise AssertionError("missing en_result")

            def get_en(xs):
                e = __builtins__.enumerate(xs) if hasattr(__builtins__, "enumerate") else __builtins__["enumerate"](xs)
                saved.append(e)
                return e

            def loop_helper(xs):
                total = 0
                for i, x in get_en(xs):
                    total += i + x
                return total

            xs = list(range(80))
            for _ in range(5):
                saved.clear()
                t = loop_helper(xs)
            print("helper", t, get_pair(saved[-1]))

            # Now train a loop using builtin enumerate, then monkey-patch
            # globals()['enumerate'] to return an escaped enumerate object.
            def loop_global(xs):
                total = 0
                for i, x in enumerate(xs):
                    total += i + x
                return total

            for _ in range(10):
                t1 = loop_global(xs)

            saved.clear()
            globals()["enumerate"] = get_en
            try:
                t2 = loop_global(xs)
            finally:
                globals().pop("enumerate", None)
            print("monkey", t1, t2, get_pair(saved[-1]))
        """
        out = _check_all_modes(self, source)
        self.assertIn("helper 6320 (79, 79)", out)
        self.assertIn("monkey 6320 6320 (79, 79)", out)

    def test_trace_residual_call_publish_after_close(self):
        # Covers Neon #8: traced residual GetAttr, Add, and GetItem calls
        # must close spent temporary operands before publishing dst.
        source = """
            events = []

            class Old:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    events.append(("old", self.tag))

            class RAdd:
                def __init__(self, tag):
                    self.tag = tag
                def __radd__(self, other):
                    return other + self.tag
                def __del__(self):
                    events.append(("radd", self.tag))

            class CustomIdx:
                def __init__(self, tag):
                    self.tag = tag
                def __getitem__(self, k):
                    return self.tag + k
                def __del__(self):
                    events.append(("cidx", self.tag))

            class PropHost:
                def __init__(self, tag):
                    self.tag = tag
                @property
                def p(self):
                    return self.tag + 1
                def __del__(self):
                    events.append(("phost", self.tag))

            def run_radd():
                r = None
                for i in range(60):
                    r = Old(("a", i))
                    r = 1 + RAdd(i)
                return r

            def run_cidx():
                r = None
                for i in range(60):
                    r = Old(("i", i))
                    r = CustomIdx(i)[2]
                return r

            def run_prop():
                r = None
                for i in range(60):
                    r = Old(("p", i))
                    r = PropHost(i).p
                return r

            for fn in (run_radd, run_cidx):
                events.clear()
                res = fn()
                print(fn.__name__, res, events[:4], events[-4:])
        """
        out = _check_all_modes(self, source)
        self.assertIn("('radd', 0), ('old', ('a', 0))", out)
        self.assertIn("('cidx', 0), ('old', ('i', 0))", out)

        # Also check residual GetAttr property under trace modes.
        prop_src = source + """
            events.clear()
            res = run_prop()
            print("run_prop", res, events[:4], events[-4:])
        """
        out_prop = _check_all_modes(
            self,
            prop_src,
            modes=(
                ("jit=off", {"PYTHON_TRACE": "always"}),
                ("jit=off", {"PYTHON_TRACE": "deopt"}),
            ),
        )
        self.assertIn("('phost', 0), ('old', ('p', 0))", out_prop)

    def test_trace_sunk_tuple_reverse_close_order(self):
        # Covers Neon #10: sunk tuple replacement own.Close runs in reverse
        # (ob_item[n-1..0]) matching tuple_dealloc.
        source = """
            events = []

            class Tag:
                def __init__(self, name):
                    self.name = name
                def __del__(self):
                    events.append(self.name)

            def run():
                s = 0
                for i in range(60):
                    t = (Tag(f"a{i}"), Tag(f"b{i}"), Tag(f"c{i}"))
                    s += len(t)
                    if i == 59:
                        break
                return s

            res = run()
            print(res, events[:6], events[-6:])
        """
        out = _check_all_modes(self, source)
        self.assertIn("'c0', 'b0', 'a0'", out)
        self.assertIn("'c59', 'b59', 'a59'", out)

    def test_trace_hardening_peeled_owned_slot_and_forwarded_items(self):
        # Covers H1 (rc.c multi-load owned_slot_map), H2 (state.c write scan
        # from src+1), and H3 (pass.c enumerate with forwarded List.items).
        source = """
            class Box:
                def __init__(self, v):
                    self.v = v

            def peeled_slot_rebind(n):
                x = Box(0)
                acc = 0
                for i in range(n):
                    a = x.v
                    if i % 3 == 0:
                        x = Box(i)
                    b = x.v
                    acc += a + b
                return acc

            def enum_forwarded_items():
                xs = [i * 2 for i in range(80)]
                acc = 0
                # Access xs[0] before enumerate(xs) in the same hot region
                # so load_elim can forward List.items.
                for r in range(5):
                    acc += xs[0]
                    for i, v in enumerate(xs):
                        acc += i + v
                return acc

            print(peeled_slot_rebind(120), enum_forwarded_items())
        """
        _check_all_modes(self, source)


if __name__ == "__main__":
    unittest.main()

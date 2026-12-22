"""Tests of the bindings of builtin functions to bodies of their module file
(Python/bltinmodule.rop, Tools/cases_generator/rop_bind.py): the grammar,
the generated binding macros and templates, each body against the generic
call (_testinternalcapi.call_binding), and the bound calls in every tier."""

import functools
import math
import struct
import sys
import textwrap
import unittest
from fractions import Fraction
from pathlib import Path

from test import test_tools
from test.support import cpython_only, import_helper, script_helper

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_bind
    import rop_check
    import rop_generator
    import rop_print
    import rop_syntax
    import rop_templates
    import rop_verify
    from rop_model import RopError

ROOT = Path(test_tools.basepath)
MODULE = ROOT / "Python" / "bltinmodule.rop"
BOUND = {"len": 1, "isinstance": 2, "abs": 1, "min": 2, "max": 2}
MATH_BOUND = {name: 1 for name in ("sqrt", "sin", "cos", "tan", "atan", "exp", "log", "log2",
                                   "log10", "fabs", "floor", "ceil", "isfinite", "isnan",
                                   "isinf")}
# The methods of exact builtin types, bound with their receiver
METHOD_BOUND = {"append": 2}


@functools.cache
def _source_files():
    return tuple(rop_check.source_files())


@functools.cache
def _parsed_sources():
    return tuple((p, rop_syntax.parse(p.read_text(), str(p))) for p in _source_files())


def program_with(old="", new="", path=MODULE):
    """The program with the first old of the file at path (the builtins
    module file) replaced by new"""
    files = []
    for p, parsed in _parsed_sources():
        if p == path:
            text = p.read_text()
            assert old in text, old
            text = text.replace(old, new, 1)
            files.append(rop_syntax.parse(text, str(p)))
        else:
            files.append(parsed)
    return rop_check.load_files(files)


def messages(old, new, path=MODULE):
    return [d.message for d in program_with(old, new, path).diagnostics]


class GrammarTests(unittest.TestCase):

    def test_module_and_bind_print_back(self):
        f = rop_syntax.parse(MODULE.read_text(), "bltinmodule.rop")
        text = rop_print.print_file(f)
        self.assertIn("module builtins;", text)
        self.assertIn('bind "isinstance"(x: Any, c: Any) -> builtins.Isinstance;',
                      text)
        path = ROOT / "Objects" / "listobject.rop"
        text = rop_print.print_file(rop_syntax.parse(path.read_text(), "listobject.rop"))
        self.assertIn('bind method "append"(self: Exact<list>, x: Any) -> list.Append;', text)
        self.assertEqual(rop_print.print_file(rop_syntax.parse(text, "again.rop")), text)

    def test_module_names_no_root_dialect(self):
        with self.assertRaises(RopError):
            rop_syntax.parse("module py;\n", "m.rop")

    def test_bind_belongs_in_a_module_file(self):
        calls = rop_check.ROP_DIR / "calls.rop"
        text = calls.read_text()
        found = messages(text, text + '\nbind "len"(x: Any) -> obj.ExactList;\n', calls)
        self.assertTrue(any("a `bind` belongs in a module file" in m for m in found), found)

    def test_a_module_declares_its_own_names(self):
        found = messages("macro builtins.Max2(", "macro obj.Max2(")
        self.assertTrue(any("module builtins declares only builtins.* names" in m
                            for m in found), found)

    def test_a_function_is_bound_once(self):
        found = messages('bind "max"(a: Any, b: Any) -> builtins.Max2;',
                         'bind "min"(a: Any, b: Any) -> builtins.Max2;')
        self.assertTrue(any("min is bound twice" in m for m in found), found)

    def test_a_body_runs_no_python(self):
        found = messages("macro builtins.Abs(%x: B)\n  cases(int(%s: Scaled51), float(%d: F64), "
                         "refused())\n  effects()",
                         "macro builtins.Abs(%x: B)\n  cases(int(%s: Scaled51), float(%d: F64), "
                         "refused())\n  effects(runs_python)")
        self.assertTrue(any("a bound body runs no Python" in m for m in found), found)

    def test_an_exact_admission_needs_a_deciding_test(self):
        found = messages('self: Exact<list>', 'self: Exact<bytes>',
                         ROOT / "Objects" / "listobject.rop")
        self.assertTrue(any("decides obj.IsExact(v, bytes)" in m for m in found), found)

    def test_the_bound_arities(self):
        found = messages('bind "abs"(x: Any)', 'bind "abs"(x: Any, y: Any, z: Any)')
        self.assertTrue(any("a binding of 3 arguments" in m for m in found), found)


class GeneratedTests(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.program = rop_verify.verified(
            rop_check.load_files([parsed for _, parsed in _parsed_sources()]))
        assert not cls.program.diagnostics, cls.program.diagnostics
        cls.products = rop_generator.lower_all(cls.program,
                                               rop_generator.number_arms(cls.program))

    def test_each_bind_is_a_bound_function(self):
        self.assertEqual({b.bind.function: b.arity for b in self.program.bound},
                         {**BOUND, **MATH_BOUND, **METHOD_BOUND})
        self.assertEqual([b.index for b in self.program.bound],
                         list(range(len(self.program.bound))))

    def test_the_binding_macro_admits_calls_and_boxes(self):
        b = next(b for b in self.program.bound if b.bind.function == "isinstance")
        macro = self.program.macros[b.macro]
        self.assertEqual([c.name for c in macro.result.cases], ["value", "refused"])
        parsed_tuple = tuple(parsed for _, parsed in _parsed_sources())
        binding_sources = rop_bind.binding_source(parsed_tuple)[1]
        text = rop_print.print_file(rop_syntax.parse(
            next(text for name, text in binding_sources if "builtins" in name),
            "bindings"))
        lists = rop_print.print_file(rop_syntax.parse(
            next(text for name, text in binding_sources if "list" in name),
            "bindings"))
        self.assertIn("%self_admitted = obj.ExactList %self : Bool", lists)
        self.assertIn("builtins.Isinstance %x, %c -> value ^Case0, refused ^Refused", text)
        self.assertIn("val.TruthObject %r0, false : O", text)

    def test_a_body_declares_only_what_the_call_declares(self):
        found = messages("macro builtins.Min2(%a: B, %b: B)\n"
                         "  cases(int(%s: Scaled51), float(%d: F64), refused())\n"
                         "  effects()",
                         "macro builtins.Min2(%a: B, %b: B)\n"
                         "  cases(int(%s: Scaled51), float(%d: F64), refused())\n"
                         "  effects(writes)")
        self.assertTrue(any("which call.Bound2 does not" in m for m in found), found)

    def test_each_bound_arm_has_a_template_per_binding(self):
        tpls, _, _ = rop_templates.build_all(self.products)
        variants = {(t.handler, t.binding): t for t in tpls if t.binding is not None}
        for b in self.program.bound:
            arms = [h for h, k in variants if k == b.index]
            with self.subTest(function=b.bind.function):
                self.assertTrue(arms)
                for h in arms:
                    t = variants[(h, b.index)]
                    self.assertTrue(t.traceable, t.reason)
                    kind = "BoundMethod" if b.bind.method else "Bound"
                    self.assertTrue(h.startswith(f"ROP_HANDLER_Call_{kind}{b.arity}"), h)
        # The variants follow the arms and are not arms of the metadata
        names = {arm for arm, _, _ in rop_templates.traceable_table(self.products)}
        self.assertFalse(any(".len" in n or ".abs" in n for n in names))

    def test_a_bound_arm_logs_its_arguments(self):
        import rop_record
        for name, first, n in (("Call.Bound1", 0, 1), ("Call.Bound2", 0, 2),
                               ("Call.BoundMethod2", -1, 2)):
            logged = rop_record.logged_operands(self.program, self.program.arms[name])
            positions = [o.position for o in logged]
            with self.subTest(arm=name):
                # A method's receiver is the call's self slot, element -1
                self.assertEqual(
                    [p for p in positions if p >= rop_record.CALL_SELF],
                    [rop_record.CALL_ELEMENT + k for k in range(first, first + n)])


class L(list):
    pass


class Plain:
    pass


class Proxy:
    """An instance whose __class__ is another class: isinstance consults it"""
    @property
    def __class__(self):
        return int


class Meta(type):
    """A metaclass that keeps type's __instancecheck__"""


class Classed(metaclass=Meta):
    pass


class Subclassed(Classed):
    pass


class Checking(type):
    """A metaclass whose __instancecheck__ answers for itself"""
    def __instancecheck__(cls, instance):
        return instance == 7


class Checked(metaclass=Checking):
    pass


NAN = float("nan")

# (function, arguments): every case of each body and every refusal
CORPUS = [
    (len, ([],)), (len, ([1, 2, 3],)), (len, ((),)), (len, ((1,),)),
    (len, ("abc",)), (len, ({1: 2},)), (len, (L([1]),)), (len, (range(3),)),
    (isinstance, (1, int)), (isinstance, (True, int)), (isinstance, (L(), list)),
    (isinstance, (Plain(), Plain)), (isinstance, (1, str)), (isinstance, (1, (int, str))),
    (isinstance, (1, Plain)), (isinstance, ([], L)), (isinstance, (Plain(), int)),
    (isinstance, (1.5, str)), (isinstance, (Proxy(), int)), (isinstance, (Proxy(), Proxy)),
    (isinstance, (Proxy(), str)),
    # classes of a metaclass, tuples of classes, and what is neither
    *[(isinstance, (x, c)) for x in (Classed(), Subclassed(), Plain(), 1, 7, Proxy())
      for c in (Classed, Subclassed, Checked, (Classed, int), (Plain, Subclassed), (),
                (int, Checked), ((int,), str), int | str, 5)],
    (abs, (-3,)), (abs, (3,)), (abs, (0,)), (abs, (-2**50,)), (abs, (2**49,)),
    (abs, (-2**60,)), (abs, (True,)), (abs, (-1.5,)), (abs, (-0.0,)), (abs, (NAN,)),
    (abs, (-math.inf,)), (abs, (Fraction(-1, 2),)),
    (min, (1, 2)), (min, (2, 1)), (min, (1, 1.0)), (min, (1.0, 2.0)), (min, (-0.0, 0.0)),
    (min, (0.0, -0.0)), (min, (NAN, 1.0)), (min, (1.0, NAN)), (min, ("a", "b")),
    (min, (True, 2)), (min, (2**60, 1)),
    (max, (1, 2)), (max, (2, 1)), (max, (1.0, 2)), (max, (1.0, 2.0)), (max, (-0.0, 0.0)),
    (max, (0.0, -0.0)), (max, (NAN, 1.0)), (max, (1.0, NAN)), (max, ((1,), (2,))),
]


def same(a, b):
    """a and b are the same value: the same type, and for a float the same
    bits (a NaN by its sign)"""
    if type(a) is not type(b):
        return False
    if isinstance(a, float):
        if math.isnan(a) or math.isnan(b):
            return math.isnan(a) and math.isnan(b) and \
                math.copysign(1, a) == math.copysign(1, b)
        return struct.pack("<d", a) == struct.pack("<d", b)
    return a == b and (a is b or not isinstance(a, bool))


@cpython_only
class DifferentialTests(unittest.TestCase):
    """Each body against the generic call: a value is the call's; a refusal
    does nothing"""

    def setUp(self):
        self.capi = import_helper.import_module("_testinternalcapi")

    def test_every_body_agrees_with_the_generic_call(self):
        reached = {name: set() for name in BOUND}
        for fn, args in CORPUS:
            with self.subTest(fn=fn.__name__, args=args):
                before = [sys.getrefcount(a) for a in args]
                status, value = self.capi.call_binding(fn.__name__, *args)
                after = [sys.getrefcount(a) for a in args]
                self.assertEqual(before, after)
                reached[fn.__name__].add(status)
                if status == 0:
                    expected = fn(*args)
                    self.assertTrue(same(value, expected), (value, expected))
                else:
                    self.assertEqual(status, 1)
                    self.assertIsNone(value)
        # Each function computes some calls and refuses others
        self.assertEqual(reached, {name: {0, 1} for name in BOUND})

    def test_a_refusal_is_the_generic_calls_answer(self):
        self.assertEqual(self.capi.call_binding("abs", -2**60), (1, None))
        self.assertEqual(abs(-2**60), 2**60)
        # A false isinstance is a value, unless x's __class__ may differ from its type
        self.assertEqual(self.capi.call_binding("isinstance", 1, str), (0, False))
        self.assertEqual(self.capi.call_binding("isinstance", Proxy(), str), (1, None))
        self.assertFalse(isinstance(Proxy(), str))
        self.assertTrue(isinstance(Proxy(), int))

    def test_only_the_bound_arities(self):
        with self.assertRaises(ValueError):
            self.capi.call_binding("min", 1)
        with self.assertRaises(ValueError):
            self.capi.call_binding("sorted", [])


# Loops over the bound builtins whose operands change kind on the way: the
# bound sites adapt, refuse, miss and exit, and a rebound global is not the
# builtin
LOOPS = """
import builtins

class L(list):
    pass

def lens(seqs):
    s = 0
    for x in seqs:
        s += len(x)
    return s

def absolute(xs):
    out = []
    for x in xs:
        out.append(abs(x))
    return out

def extremes(pairs):
    out = []
    for a, b in pairs:
        out.append((min(a, b), max(a, b)))
    return out

def instances(xs, c):
    n = 0
    for x in xs:
        n += isinstance(x, c)
    return n

def either(fs, a, b):
    # One site, two bindings: the site respecializes
    out = []
    for f in fs:
        out.append(f(a, b))
    return out

def shadowed(n):
    global len
    s = 0
    for i in range(n):
        if i == n // 2:
            len = lambda x: 100
        s += len([i])
    del len
    return s

nan = float("nan")
seqs = [[1, 2]] * 40 + [(1,)] * 40 + ["abc"] * 5 + [L([1])] * 5 + [[]] * 40
nums = [-i for i in range(60)] + [-1.5, -0.0, nan, 2 ** 60, -(2 ** 50)] * 10 + [True, -3] * 10
pairs = ([(i, 60 - i) for i in range(60)] + [(-0.0, 0.0), (0.0, -0.0), (nan, 1.0),
         (1.0, nan), (1, 2.0)] * 10 + [("a", "b")] * 5 + [(i, i) for i in range(30)])
objs = [1] * 40 + [True] * 20 + ["s"] * 20 + [L()] * 20
results = [lens(seqs), [repr(v) for v in absolute(nums)],
           [repr(v) for v in extremes(pairs)], instances(objs, int),
           instances(objs, list), instances(objs, (int, str)),
           either([min] * 40 + [max] * 40 + [min, max] * 20, 3, 5), shadowed(100)]
print(repr(results))
"""

TIERS = [
    {"PYTHON_JIT": "off"},
    {"PYTHON_JIT": "on"},
    {"PYTHON_JIT": "always"},
    {"PYTHON_JIT": "on", "PYTHON_TRACE": "always"},
    {"PYTHON_JIT": "on", "PYTHON_TRACE": "exits"},
    {"PYTHON_JIT": "always", "PYTHON_TRACE": "always"},
]


@cpython_only
class TierTests(unittest.TestCase):
    """The bound calls give the generic calls' answers in the interpreter,
    the baseline and traces"""

    def run_loops(self, env):
        res = script_helper.assert_python_ok("-c", textwrap.dedent(LOOPS), __isolated=False,
                                             **env)
        return res.out.decode().splitlines()[-1]

    def test_every_tier_gives_the_generic_answers(self):
        expected = self.run_loops({"PYTHON_JIT": "off", "PYTHON_TRACE": "off"})
        for env in TIERS:
            with self.subTest(**env):
                self.assertEqual(self.run_loops(env), expected)


if __name__ == "__main__":
    unittest.main()

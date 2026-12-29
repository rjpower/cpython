"""The declarations the trace compiler trusts, tested by running the rows.

The generator's contract table (rop_jit_ops.contract_tests) names every
leaf or primitive with `test(...) decides` and every one that `ensures`
facts.  Each row runs through its evaluation adapter, the one the log
compiler's fold calls, on a corpus of operands, and its declared facts are
checked against facts that Python evaluates on its own: a true test implies
its facts, a deciding test's facts imply true, and each ensured fact holds
of its subject when the row takes the fact's case (jit.md §3.2).

The trace compiler also expands a candidate arm in place of a generic word
when the logged facts admit it (jit.md §6.3).  For every candidate of a
generic word with an immediate member (rop_record's candidate tables and
member sets), the candidate forced on its word must give what the generic
arm gives on every operand pair, those it misses and the cold cases
included: the same result or exception, and the same operand counts.
"""

import copy
import dis
import functools
import itertools
import math
import operator
import struct
import sys
import textwrap
import types
import unittest
from pathlib import Path

from test import support, test_tools
from test.support import script_helper

_testinternalcapi = support.import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_eval_row"):
    raise unittest.SkipTest("the trace JIT is not built")
test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_cgen
    import rop_check
    import rop_record
    import rop_syntax
    import rop_jit_ops
    import rop_verify

capi = _testinternalcapi
ROOT = Path(test_tools.basepath)
F = rop_jit_ops.Fact
Rep = rop_jit_ops.Rep
RESULT = rop_jit_ops.RESULT

INT_MIN, INT_MAX = -2**50, 2**50 - 1    # Py_INT_MIN, Py_INT_MAX
INT_SHIFT = 13                          # Py_INT_SHIFT
NULL = object()                         # the NULL word

NB_OPS = range(len(dis._nb_ops))
NB_INPLACE_ADD = [name for name, _ in dis._nb_ops].index("NB_INPLACE_ADD")


# Preconditions of a row's C function that its declaration does not state
# as facts: the function asserts them.  The corpus keeps to them.
ASSERTED = {
    "val.FromInlineInt": lambda v: INT_MIN <= v <= INT_MAX,
    # The count is 0 or more, a is not 0, and the result leaves int51
    "arith.LshiftWide": lambda a, b: a != 0 and 0 <= b <= 64
                                     and not INT_MIN <= a << b <= INT_MAX,
}

# Operands that are an enum's members (the NB_* operator), by row
MEMBERS = {}

def int_op_admits(op, b):
    name = dis._nb_ops[op][0].replace("INPLACE_", "")
    if name in ("NB_FLOOR_DIVIDE", "NB_REMAINDER"):
        return b != 0
    if name in ("NB_LSHIFT", "NB_RSHIFT"):
        return 0 <= b <= 64     # and no huge result
    return name in ("NB_MULTIPLY", "NB_SUBTRACT", "NB_AND", "NB_OR", "NB_XOR") or op == NB_INPLACE_ADD


# Rows whose facts no Python value can state: a tagged index is a cursor
# word, never a language value.
UNCHECKABLE = {
    "val.TagIndex": "its payload is a tagged index, which no Python value is",
    "val.IsTaggedIndex": "a tagged index is a cursor word, which no Python value is",
    "obj.AsciiCharAt": "takes a raw Obj<Unicode> pointer and in-bounds Size index",
}


class Sub:
    """Subclasses of each builtin the facts name"""
    class Int(int): pass
    class Float(float): pass
    class Str(str): pass
    class Bytes(bytes): pass
    class Tuple(tuple): pass
    class List(list): pass
    class Dict(dict): pass
    class Set(set): pass
    class FrozenSet(frozenset): pass


class Equal:
    def __eq__(self, other):
        return True

    def __hash__(self):
        return 0


class SelfIterator:
    """Its own iterator through Python methods: tp_iter is slot_tp_iter, not
    PyObject_SelfIter"""
    def __iter__(self):
        return self

    def __next__(self):
        raise StopIteration


def generator():
    yield 1


WORDS = [
    0, 1, -1, 7, INT_MAX, INT_MIN, INT_MAX + 1, INT_MIN - 1, 2**63 - 1, -2**63, 2**100,
    True, False,
    0.0, -0.0, 1.5, -2.25, 1e308, 5e-324, math.inf, -math.inf, math.nan,
    "", "a", "abc", "\x7f", "\x80", "é", "€", "\U0001f600", "a\U0001f600",
    b"", b"x", bytearray(b"x"),
    (), (1, 2), [], [1], {}, {1: 2}, set(), {1}, frozenset(), frozenset({1}),
    None, Ellipsis, NotImplemented, Equal(), object(), int, len,
    iter([]), iter([1]), iter(()), iter(range(3)), iter(range(2**70, 2**70 + 1)),
    iter("ab"), iter(b"x"), iter({}), generator(), SelfIterator(), frozendict({1: 2}),
    range(2), slice(1), 1j,
    Sub.Int(1), Sub.Int(2**60), Sub.Float(1.5), Sub.Str("a"), Sub.Bytes(b"x"),
    Sub.Tuple(), Sub.List(), Sub.Dict(), Sub.Set(), Sub.FrozenSet(),
    NULL,
]
I64 = [0, 1, -1, 2, INT_MAX, INT_MIN, INT_MAX + 1, INT_MIN - 1, 2**62, 2**63 - 1, -2**63]
SCALED = [0, 1, -1, 3, -7, INT_MAX, INT_MIN, 2**30, -2**30]
F64 = [0.0, -0.0, 1.0, -1.5, 1e308, -1e308, 5e-324, math.inf, -math.inf, math.nan]
BOOL = [0, 1]
SIZE = [0, 1, 2, 5, 1000, 2**60]
CORPUS = {Rep.WORD: WORDS, Rep.I64: I64, Rep.SCALED: SCALED, Rep.F64: F64,
          Rep.BOOL: BOOL, Rep.SIZE: SIZE}

# The C type objects the facts name
TYPES = {
    "PyLong_Type": int, "PyFloat_Type": float, "PyUnicode_Type": str, "PyBool_Type": bool,
    "_PyNone_Type": type(None), "PyList_Type": list, "PyTuple_Type": tuple,
    "PyDict_Type": dict, "PySet_Type": set, "PyFrozenSet_Type": frozenset,
    "PyListIter_Type": type(iter([])), "PyRangeIter_Type": type(iter(range(0))),
}


def inline_int(v):
    return type(v) is int and INT_MIN <= v <= INT_MAX


def inline_float(v):
    return type(v) is float and not math.isnan(v)


# Iterator types whose iternext is not yet a value slot (their tp_iternext
# only): obj.HasIternextValue fails of them though they define __next__
NO_ITERNEXT_VALUE = {type(iter("a"))}
# A heap type's iternext value slot is the slot dispatcher, whether or not
# it defines __next__ (typeobject.c slot_tp_iternext_value)
Py_TPFLAGS_HEAPTYPE = 1 << 9

# The types that iterate their instances by index (_tp_iteritem), which a
# subtype inherits with their __iter__
BY_INDEX = (bytes, list, tuple, str)


def iter_self(v):
    """tp_iter is PyObject_SelfIter: a C slot's __iter__ that gives v back"""
    method = getattr(type(v), "__iter__", None)
    return isinstance(method, types.WrapperDescriptorType) and iter(v) is v


def fact_holds(fact, v, ty):
    """The fact of v, a Python value, evaluated without the runtime"""
    if fact is F.PRESENT:
        return v is not NULL
    if v is NULL:
        return False
    match fact:
        case F.INLINE_INT:
            return inline_int(v)
        case F.INLINE_FLOAT:
            return inline_float(v)
        case F.INLINE_NUMBER:
            return inline_int(v) or inline_float(v)
        case F.OBJECT:
            return not (inline_int(v) or inline_float(v))
        case F.TAGGED_INDEX:
            return False
        case F.EXACT:
            return type(v) is TYPES[ty]
        case F.INT_OUTSIDE:
            return not INT_MIN <= v <= INT_MAX
        case F.NOT_NAN:
            return not math.isnan(v)
        case F.COMPACT_ASCII:
            return type(v) is str and v.isascii()
        case F.EXACT_ANY_SET:
            return type(v) in (set, frozenset)
        case F.EXACT_ANY_DICT:
            return type(v) in (dict, frozendict)
        case F.ITER_SELF:
            return iter_self(v)
        case F.ITER_BY_INDEX:
            return any(isinstance(v, b) and type(v).__iter__ is b.__iter__ for b in BY_INDEX)
        case F.HAS_ITERNEXT_VALUE:
            return (type(v).__flags__ & Py_TPFLAGS_HEAPTYPE != 0
                    or hasattr(type(v), "__next__") and type(v) not in NO_ITERNEXT_VALUE)
    raise AssertionError(f"no Python test of {fact!r}")


def encode(rep, v):
    """The operand word of v in rep: a borrowed word for a value"""
    match rep:
        case Rep.WORD:
            return 0 if v is NULL else capi.trace_borrow_word(v)
        case Rep.SCALED:
            return (v << INT_SHIFT) & (2**64 - 1)
        case Rep.F64:
            return struct.unpack("<Q", struct.pack("<d", v))[0]
    return v & (2**64 - 1)


def decode(rep, bits, owned):
    """The Python value of a payload word; an owned word is taken here.
    Returns (value, canonical): canonical, for a word, that it is the
    canonical word of its value"""
    signed = bits - 2**64 if bits >= 2**63 else bits
    match rep:
        case Rep.NONE:
            return None, True
        case Rep.WORD:
            if bits == 0:
                return NULL, True
            v = capi.trace_word_object(bits)
            canonical = capi.trace_borrow_word(v) == bits
            if owned:
                capi.trace_take_word(bits)
            return v, canonical
        case Rep.F64:
            return struct.unpack("<d", struct.pack("<Q", bits))[0], True
        case Rep.SCALED:
            return signed >> INT_SHIFT, True
        case Rep.BOOL:
            return bool(bits & 1), True
    return signed, True


def show(v):
    if v is NULL:
        return "NULL"
    if isinstance(v, int) and v.bit_length() > 128:
        return f"{type(v).__name__} of {v.bit_length()} bits"
    return f"{type(v).__name__} {v!r}"


def check_row(row):
    """The contract violations of row on the corpus, as messages"""
    errors = []
    asserted = ASSERTED.get(row.name)
    # A word that is not a Maybe holds a value: NULL only for a Maybe
    members = MEMBERS.get(row.name, {})
    pools = [members.get(i) or [v for v in CORPUS[rep] if v is not NULL or row.maybe >> i & 1]
             for i, rep in enumerate(row.args)]
    for args in itertools.product(*pools):
        if not all(fact_holds(f, args[i], ty) for f, i, ty in row.requires):
            continue
        if asserted is not None and not asserted(*args):
            continue
        counts = [sys.getrefcount(a) for a in args]
        ret = capi.trace_eval_row(row.name, tuple(encode(r, a) for r, a in zip(row.args, args)))
        if ret is None:
            return [f"{row.name} has no evaluation adapter"]
        case, bits, exc = ret
        if exc is not None and row.cases[case] is not Rep.NONE:
            errors.append(f"{row.name}{args!r}: case {case} has a payload but raised {exc!r}")
        value, canonical = decode(row.cases[case], bits, row.owned >> case & 1)
        where = f"{row.name}({', '.join(map(show, args))}) -> case {case}, {show(value)}"
        if not canonical:
            errors.append(f"{where}: the payload word is not canonical")
        if row.tests:
            facts = all(fact_holds(f, args[i], ty) for f, i, ty in row.tests)
            if value and not facts:
                errors.append(f"{where}: true, but its test facts do not hold")
            if row.decides and facts and not value:
                errors.append(f"{where}: false, but its deciding facts hold")
        if row.sufficient:
            sets = [all(fact_holds(f, args[i], ty) for f, i, ty in s) for s in row.sufficient]
            if any(sets) and not value:
                errors.append(f"{where}: false, but sufficient set {sets.index(True)} holds")
            if row.sufficient_decides and value and not any(sets):
                errors.append(f"{where}: true, but none of its deciding sets holds")
        for n, f, subject, ty in row.ensures:
            if n == case and not fact_holds(f, value if subject == RESULT else args[subject], ty):
                errors.append(f"{where}: case {n} ensures {f.name}, which does not hold")
        # The payload may be an operand: drop it before counting
        value = None
        if [sys.getrefcount(a) for a in args] != counts:
            errors.append(f"{where}: an operand's count changed")
    return errors


def contract_rows(program):
    return [row for row in rop_jit_ops.contract_tests(program)
            if row.excluded is None and row.name not in UNCHECKABLE]


@functools.cache
def _parsed_rop_dir():
    return tuple(
        (path, rop_syntax.parse(path.read_text(), path.name))
        for path in sorted((ROOT / "Python" / "register_ops").rglob("*.rop"))
    )


@functools.cache
def _verified_rop_dir_program():
    program = rop_verify.verified(
        rop_check.load_files([parsed for _, parsed in _parsed_rop_dir()]))
    assert not program.diagnostics, program.diagnostics
    return program


@functools.cache
def _verified_source_program():
    program = rop_verify.load(rop_check.source_files())
    assert not program.diagnostics, program.diagnostics
    return program


def edited_program(filename, old, new):
    files = []
    for path, parsed in _parsed_rop_dir():
        if path.name == filename:
            text = path.read_text()
            assert old in text, old
            text = text.replace(old, new, 1)
            files.append(rop_syntax.parse(text, path.name))
        else:
            files.append(parsed)
    program = rop_verify.verified(rop_check.check(files))
    assert not program.diagnostics, program.diagnostics
    return program


class ContractTableTests(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.program = _verified_rop_dir_program()
        cls.table = rop_jit_ops.contract_tests(cls.program)

    def test_the_table_names_the_trusted_rows(self):
        names = {row.name for row in self.table}
        for name in ("obj.ExactAnySet", "obj.ExactAnyDict",
                     "obj.IterSelf", "obj.IterByIndex", "obj.HasIternextValue",
                     "val.FloatOperands",
                     "val.AsDouble", "arith.BoxFloat", "val.FloatWord"):
            self.assertIn(name, names)
        # Each row the test leaves out says why
        for row in self.table:
            if row.excluded is not None:
                self.assertTrue(row.excluded)

    def test_declarations_hold_of_the_rows(self):
        for row in contract_rows(self.program):
            with self.subTest(row=row.name):
                self.assertEqual(check_row(row), [])

    maxDiff = None

    def test_a_wrong_deciding_test_fails(self):
        # exact_any_set declared to decide exact set: true on a frozenset
        program = edited_program(
            "tests.rop", "test(obj.ExactAnySet(c)) decides", "test(obj.IsExact(c, set)) decides")
        row = next(r for r in contract_rows(program) if r.name == "obj.ExactAnySet")
        errors = check_row(row)
        self.assertTrue(any("frozenset" in e and "test facts do not hold" in e
                            for e in errors), errors)

    def test_a_wrong_deciding_dict_test_fails(self):
        # exact_any_dict declared to decide exact dict: true on a frozendict
        program = edited_program(
            "tests.rop", "test(obj.ExactAnyDict(c)) decides", "test(obj.IsExact(c, dict)) decides")
        row = next(r for r in contract_rows(program) if r.name == "obj.ExactAnyDict")
        errors = check_row(row)
        self.assertTrue(any("frozendict" in e and "test facts do not hold" in e
                            for e in errors), errors)

    def test_a_wrong_type_slot_fact_fails(self):
        # iter_self declared to decide iteration by index: a list iterator
        # is its own iterator and indexes nothing
        program = edited_program(
            "iteration.rop",
            "test(obj.IterSelf(v)) decides\n  c _PyRop_IterSelf as bool\n  evidence(\n"
            "    review: \"FI. _GUARD_ITERATOR: tp_iter == PyObject_SelfIter. Decides obj.IterSelf(v).",
            "test(obj.IterByIndex(v)) decides\n  c _PyRop_IterSelf as bool\n  evidence(\n"
            "    review: \"FI. _GUARD_ITERATOR: tp_iter == PyObject_SelfIter. Decides obj.IterByIndex(v).")
        row = next(r for r in contract_rows(program) if r.name == "obj.IterSelf")
        errors = check_row(row)
        self.assertTrue(any("list_iterator" in e and "test facts do not hold" in e
                            for e in errors), errors)

    def test_the_sets_of_a_deciding_disjunction_are_checked(self):
        row = next(r for r in contract_rows(self.program) if r.name == "val.FloatOperands")
        self.assertTrue(row.sufficient_decides)
        self.assertEqual(len(row.sufficient), 2)

    def test_a_missing_deciding_set_fails(self):
        # With the int-float set dropped, an int and a float are true and
        # no set states it
        program = edited_program(
            "val.rop",
            "  sufficient(val.IsInlineNumber(a), val.IsInlineFloat(b)) decides\n",
            " decides\n")
        row = next(r for r in contract_rows(program) if r.name == "val.FloatOperands")
        errors = check_row(row)
        self.assertTrue(any("none of its deciding sets holds" in e for e in errors), errors)

    def test_a_wrong_sufficient_set_fails(self):
        # Two inline ints are not float operands
        program = edited_program(
            "val.rop", "sufficient(val.IsInlineNumber(a), val.IsInlineFloat(b)) decides",
            "sufficient(val.IsInlineNumber(a), val.IsInlineNumber(b)) decides")
        row = next(r for r in contract_rows(program) if r.name == "val.FloatOperands")
        errors = check_row(row)
        self.assertTrue(any("false, but sufficient set 1 holds" in e and "int 0" in e
                            for e in errors), errors)

    def test_a_wrong_ensured_fact_fails(self):
        program = edited_program(
            "call.rop", "ensures(result.obj.IsExact(result, float))\n  c PyValue_FromDouble",
            "ensures(result.val.IsInlineFloat(result))\n  c PyValue_FromDouble")
        row = next(r for r in contract_rows(program) if r.name == "arith.BoxFloat")
        errors = check_row(row)
        self.assertTrue(any("ensures INLINE_FLOAT" in e and "nan" in e for e in errors), errors)


# The source of a word of each family with an immediate member, by member.
# Its function takes the operands a and b.
NB = {name: symbol for name, symbol in dis._nb_ops}
RELATIONS = {"LT": "<", "LE": "<=", "EQ": "==", "NE": "!=", "GT": ">", "GE": ">="}
SOURCES = {
    # `a + b` and `a += b` of a local are words of Add and AppendText
    "Binary": {
        **{name: f"return a {symbol} b" for name, symbol in NB.items()
           if name not in ("NB_SUBSCR", "NB_ADD") and not name.startswith("NB_INPLACE_")},
        **{name: f"a {symbol} b; return a" for name, symbol in NB.items()
           if name.startswith("NB_INPLACE_") and name != "NB_INPLACE_ADD"},
        "NB_INPLACE_ADD": "c = [a]\nc[0] += b\nreturn c[0]",
    },
    # Use a 1-iteration loop so PYTHON_JIT=on's loop-free fast lowering does
    # not skip StoreElim before force_arm inspects the AppendText word.
    "AppendText": {"NB_INPLACE_ADD": "for _ in (0,):\n    a += b\nreturn a"},
    "Compare": {rel: f"return a {sym} b" for rel, sym in RELATIONS.items()},
    "TestBranch": {
        **{f"TEST_{rel}": f"if a {sym} b:\n    return True\nreturn False"
           for rel, sym in RELATIONS.items()},
        "CONTAINS": "if a in b:\n    return True\nreturn False",
    },
    "BranchTruth": {
        "BRANCH_IF_FALSE": "if a:\n    return True\nreturn False",
        "BRANCH_IF_TRUE": "if not a:\n    return True\nreturn False",
    },
}

OPERANDS = [
    0, 1, -1, 3, -7, 64, INT_MAX, INT_MIN, INT_MAX + 1, INT_MIN - 1, 2**70, True, False,
    Sub.Int(5), 0.0, -0.0, 1.5, -2.5, 1e308, math.inf, math.nan, Sub.Float(2.0),
    "", "ab", "é", Sub.Str("ab"), b"ab", None, (1,), [1], {1}, frozenset({1}), {1: 2},
    Sub.Set({1}), Equal(),
]


def tame(member, a, b):
    """Whether the pair finishes quickly: no huge powers, shifts or repeats"""
    big = lambda v: isinstance(v, int) and abs(v) > 64
    if member in ("NB_POWER", "NB_INPLACE_POWER", "NB_LSHIFT", "NB_INPLACE_LSHIFT"):
        return not big(b) and not (isinstance(b, float) and abs(b) > 64)
    if member in ("NB_MULTIPLY", "NB_INPLACE_MULTIPLY"):
        return not (big(a) and not isinstance(b, (int, float))
                    or big(b) and not isinstance(a, (int, float)))
    return True


def word_function(source):
    namespace = {}
    exec(f"def f(a, b):\n{textwrap.indent(source, '    ')}\n", namespace)
    return namespace["f"]


def word_offset(f, arm):
    """The offset of the stack op whose word takes the family's arm"""
    for ins in dis.get_instructions(f):
        try:
            capi.force_arm(f.__code__, ins.offset, arm)
        except ValueError:
            continue
        return ins.offset
    return None


def outcome(f, arm, offset, a, b):
    """f(a, b) with arm forced on its word: (result or exception, the change
    of each operand's count)"""
    # An in-place operator may change a mutable operand: each run has its own
    a, b = (copy.copy(v) if isinstance(v, (list, set, dict)) else v for v in (a, b))
    capi.force_arm(f.__code__, offset, arm)
    counts = (sys.getrefcount(a), sys.getrefcount(b))
    try:
        # Call via operator.call so PYTHON_JIT=always cannot inline `f` into
        # outcome() across force_arm() rewrites of `f`'s interpreter arm.
        r = operator.call(f, a, b)
        got = ("value", type(r), repr(r))
    except Exception as e:
        got = ("raise", type(e), str(e))
    r = None
    return got, (
        0 if sys._is_immortal(a) else sys.getrefcount(a) - counts[0],
        0 if sys._is_immortal(b) else sys.getrefcount(b) - counts[1],
    )


def candidate_members(program):
    """For each family with an immediate member: its generic arm, and each
    candidate arm with the members it runs for (its own, or every member
    for a candidate over the whole immediate)"""
    out = {}
    for name, arm in program.arms.items():
        cands = rop_record.candidate_arms(program, arm)
        members = {k for ms in program.member_sets.values()
                   if ms.arms and program.arms[next(iter(ms.arms.values()))].family == arm.family
                   for k in ms.arms}
        if not cands or not members:
            continue
        rows = []
        for c in cands:
            # A slot-class copy (Int_NB_SUBTRACT_TLL) fixes where its operands
            # live, which force_arm does not check: its base arm stands for it
            if any(c.startswith(b + "_") and set(c[len(b) + 1:]) <= set("TL")
                   for b in cands):
                continue
            cand = program.arms[c]
            rows.append((c, (cand.member,) if cand.member is not None else None))
        out[arm.family] = (name, members, rows)
    return out


def differences(f, generic, candidate, member, offset):
    errors = []
    for a, b in itertools.product(OPERANDS, OPERANDS):
        if not tame(member, a, b):
            continue
        want = outcome(f, generic, offset, a, b)
        got = outcome(f, candidate, offset, a, b)
        if got != want:
            errors.append(f"{candidate} for {member} on ({a!r}, {b!r}): {got} != {want}")
    return errors


class CandidateDifferentialTests(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.program = rop_verify.load(sorted((ROOT / "Python" / "register_ops").rglob("*.rop")))
        assert not cls.program.diagnostics
        cls.families = candidate_members(cls.program)

    def test_every_immediate_member_has_a_source(self):
        self.assertEqual(set(self.families), set(SOURCES))
        for family, (_, members, _) in self.families.items():
            self.assertLessEqual(members, set(SOURCES[family]), family)

    def test_candidates_agree_with_the_generic_arm(self):
        for family, (generic, members, rows) in self.families.items():
            for member, source in SOURCES[family].items():
                f = word_function(source)
                offset = word_offset(f, generic)
                self.assertIsNotNone(offset, (family, member))
                ran = 0
                for candidate, own in rows:
                    if own is not None and member not in own:
                        continue
                    try:
                        capi.force_arm(f.__code__, offset, candidate)
                    except ValueError:
                        continue    # another operand layout (_TLL, ...)
                    ran += 1
                    with self.subTest(candidate=candidate, member=member):
                        self.assertEqual(
                            differences(f, generic, candidate, member, offset), [])
                if member in members:
                    self.assertGreater(ran, 0, f"no candidate of {family} ran for {member}")

    def test_a_candidate_of_the_wrong_member_fails(self):
        # A member set that named Compare.Int_LT the arm of GT
        generic, _, _ = self.families["Compare"]
        f = word_function(SOURCES["Compare"]["GT"])
        offset = word_offset(f, generic)
        errors = differences(f, generic, "Compare.Int_LT", "GT", offset)
        self.assertTrue(any("on (1, 3)" in e for e in errors), errors)


if __name__ == "__main__":
    unittest.main()


# The events a scope forbids (pycore_honesty.h), by the name the C test hook
# and the generator's mask expression use
PYTHON, ALLOC, RAISE = 1, 2, 4
EVENT_BITS = {"_PyHonesty_PYTHON": PYTHON, "_PyHonesty_ALLOC": ALLOC, "_PyHonesty_RAISE": RAISE}


def forbidden(program, name):
    """The events a call of extern `name` runs under, as the generator
    derives them from its declared effects"""
    expr = rop_cgen.honesty_forbid(program.externs[name])
    return sum(EVENT_BITS[bit.strip()] for bit in expr.split("|") if bit.strip() != "0")


class HonestyMaskTests(unittest.TestCase):
    """What each class of declared effects forbids (jit.md 3.6)"""

    @classmethod
    def setUpClass(cls):
        cls.program = _verified_rop_dir_program()

    def test_a_pure_extern_may_do_nothing(self):
        self.assertEqual(forbidden(self.program, "arith.FloatPower"), PYTHON | ALLOC | RAISE)

    def test_an_allocating_extern_may_allocate_and_raise_but_not_run_python(self):
        # (obj.ListAppend: writes, allocates, releases(nodrain))
        self.assertEqual(forbidden(self.program, "obj.ListAppend"), PYTHON)

    def test_a_nodrain_release_may_not_run_python(self):
        self.assertTrue(forbidden(self.program, "own.RetireFailedCall") & PYTHON)

    def test_a_python_running_extern_may_do_anything(self):
        self.assertEqual(forbidden(self.program, "frame.DrainFinalizers"), 0)

    def test_a_transfer_row_has_no_scope(self):
        transfers = [x for x in self.program.externs.values()
                     if x.c is not None and rop_cgen.CONVENTIONS[x.c.convention].transfer]
        self.assertTrue(transfers)
        for x in transfers:
            self.assertIsNone(rop_cgen.honesty_forbid(x), x.name)


@unittest.skipUnless(hasattr(capi, "honesty_run"), "honesty scopes need an assert build")
class HonestyScopeTests(unittest.TestCase):
    """A deliberately dishonest test extern is caught under a scope that forbids
    what it does, and runs under one that allows it"""

    # behaviour: the event it is
    BEHAVIOURS = {"python": PYTHON, "drain": PYTHON, "alloc": ALLOC, "raise": RAISE}
    ALL = PYTHON | ALLOC | RAISE
    # What a behaviour needs allowed: Python allocates and raises too, and a
    # raise builds its exception
    NEEDS = {"python": ALL, "drain": PYTHON, "alloc": ALLOC, "raise": ALLOC | RAISE}

    def test_an_honest_extern_runs(self):
        for behaviour in self.BEHAVIOURS:
            with self.subTest(behaviour=behaviour):
                capi.honesty_run(0, behaviour, object())

    def test_an_extern_runs_under_a_scope_that_forbids_other_events(self):
        for behaviour, needs in self.NEEDS.items():
            with self.subTest(behaviour=behaviour):
                capi.honesty_run(self.ALL & ~needs, behaviour, object())
                capi.honesty_run(self.ALL & ~self.BEHAVIOURS[behaviour] & ~needs,
                                 behaviour, object())

    def test_a_dishonest_extern_is_caught(self):
        for behaviour, event in self.BEHAVIOURS.items():
            with self.subTest(behaviour=behaviour):
                code = ("import _testinternalcapi as c; "
                        f"c.honesty_run({event}, {behaviour!r}, object())")
                rc, out, err = script_helper.assert_python_failure(
                    "-c", code, PYTHONHONESTY="")
                self.assertIn(b"dishonest extern test.Dishonest", err)

    def test_the_scope_ends_with_the_call(self):
        for behaviour in self.BEHAVIOURS:
            with self.subTest(behaviour=behaviour):
                capi.honesty_run(self.ALL & ~self.NEEDS[behaviour], behaviour, object())
                # outside the call nothing is forbidden
                capi.honesty_run(0, behaviour, object())
                list(range(3))
                try:
                    raise ValueError
                except ValueError:
                    pass


class TraceOpMetadataTests(unittest.TestCase):
    def test_frame_allocate_declares_skip_imm_aspect(self):
        op = next(o for o in rop_jit_ops.BUILTIN_OPS
                  if o.name == rop_check.FRAME_ALLOCATE)
        self.assertEqual(op.imm, "skip")
        aspects = rop_jit_ops.op_aspects(op.name, op.cases, op.effects, op.test_only)
        self.assertTrue(aspects & rop_jit_ops.Aspect.HAS_IMM)

    def test_rejoining_cold_ensure_ops_declare_write_effects_and_dce_root(self):
        program = _verified_rop_dir_program()
        ensure = program.externs["obj.ListEnsureRoom"]
        eff_map = {e.effect: set(e.fields) for e in ensure.contract.effects}
        self.assertEqual(eff_map[rop_jit_ops.Effect.reads], {"List.size", "List.allocated"})
        self.assertEqual(eff_map[rop_jit_ops.Effect.writes], {"List.items", "List.allocated"})
        self.assertIn(rop_jit_ops.Effect.allocates, eff_map)

        machine = rop_jit_ops.machine_ops(program)
        self.assertIn("obj.ListEnsureRoom", machine)
        self.assertIn("core.ColdCallIfFalse", machine)

        cold_op = next(o for o in rop_jit_ops.CORE_OPS
                       if o.name == "core.ColdCallIfFalse")
        self.assertIn(rop_jit_ops.Effect.writes, cold_op.effects)
        self.assertIn(rop_jit_ops.Effect.allocates, cold_op.effects)
        aspects = rop_jit_ops.op_aspects(
            cold_op.name, cold_op.cases, cold_op.effects, cold_op.test_only)
        self.assertTrue(aspects & rop_jit_ops.Aspect.DCE_ROOT)

    def test_field_heap_class_and_op_writes_heap_table(self):
        program = _verified_source_program()
        HC = rop_jit_ops.HeapClass
        all_fields = rop_jit_ops.fields(program)
        field_hc = [rop_jit_ops.field_heap_class(lay, f) for lay, f in all_fields]
        entries, _, _ = rop_jit_ops.table(program)
        by_op = {e.name: e for e in entries}

        def op_writes_hc(name):
            e = by_op[name]
            if e.writes is rop_jit_ops.ALL_FIELDS:
                return HC.CONTAINERS | HC.SHAPES | HC.PYTHON
            acc = HC.NONE
            for fi in e.writes:
                acc |= field_hc[fi]
            return acc

        self.assertEqual(op_writes_hc("obj.ListPlaceItem"), HC.CONTAINERS)
        self.assertEqual(op_writes_hc("obj.ListEnsureRoom"), HC.CONTAINERS)
        self.assertEqual(op_writes_hc("obj.AppendShapeSlot"), HC.SHAPES)
        self.assertEqual(op_writes_hc("obj.StoreHintedLocked"),
                         HC.CONTAINERS | HC.SHAPES)
        self.assertEqual(op_writes_hc("call.Classify"), HC.PYTHON)
        self.assertEqual(op_writes_hc("trace.Flush"), HC.NONE)
        self.assertNotIn("val.SizeInline", program.externs)
        self.assertIn("val.SizeInline", program.macros)

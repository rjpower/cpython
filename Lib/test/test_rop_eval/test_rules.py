import itertools
import unittest

from test.test_rop_eval._support import (
    CX,
    ConstCond,
    FactCond,
    HARNESS,
    K,
    LayoutType,
    NonNegCond,
    PROGRAM,
    PatternApp,
    PatternNum,
    PatternVar,
    RepCond,
    RewriteRule,
    Scalar,
    ScalarType,
    make_words,
    rop_check,
    rop_eval,
    rop_rules,
    rop_syntax,
    same_value,
    value_pool,
)

# The builtin operations a rule's pattern or result may apply, on 64-bit words
BUILTINS = {
    "arith.Add": lambda a, b: rop_eval.u64(a + b),
    "arith.Sub": lambda a, b: rop_eval.u64(a - b),
    "arith.Mul": lambda a, b: rop_eval.u64(a * b),
    "arith.And": lambda a, b: rop_eval.u64(a & b),
    "arith.Or": lambda a, b: rop_eval.u64(a | b),
    "arith.Xor": lambda a, b: rop_eval.u64(a ^ b),
    "arith.Eq": lambda a, b: int(rop_eval.u64(a) == rop_eval.u64(b)),
    "arith.Ne": lambda a, b: int(rop_eval.u64(a) != rop_eval.u64(b)),
    "arith.Lt": lambda a, b: int(rop_eval.s64(a) < rop_eval.s64(b)),
    "arith.Le": lambda a, b: int(rop_eval.s64(a) <= rop_eval.s64(b)),
    "arith.LtU": lambda a, b: int(rop_eval.u64(a) < rop_eval.u64(b)),
    "arith.Shl": lambda a, b: rop_eval.u64(a << (b & 63)),
    "arith.Shr": lambda a, b: rop_eval.u64(rop_eval.s64(a) >> (b & 63)),
    "arith.ShrU": lambda a, b: rop_eval.u64(rop_eval.u64(a) >> (b & 63)),
}
INTS = [0, 1, 2, 7, 2**63, 2**64 - 1]


class NoMatch(Exception):
    """The sample is not an instance of the rule's pattern"""


def call(x, args):
    "A row on values, by its model or the build: its case name and payload"
    if not rop_eval.requires_hold(CX, x, args):
        raise NoMatch
    model = rop_eval.MODELS.get(x.name)
    if model is None:
        return HARNESS.leaves.call(x, args)
    result = model(CX, *args)
    return result if isinstance(x.result, rop_eval.Cases) else ("result", (result,))


def value(program, term, env, matching):
    """The value of a term of a rule.  In a pattern, a case that is not the
    named one means the sample does not match"""
    if isinstance(term, PatternNum):
        return term.value
    if isinstance(term, PatternVar):
        return env[term.name]
    args = [value(program, a, env, matching) for a in term.args]
    if term.op in BUILTINS:
        return BUILTINS[term.op](*args)
    case, payload = call(program.externs[term.op], args)
    if matching and term.case is not None and case != term.case:
        raise NoMatch
    return payload[0]


def pool(t, words):
    if t is None:
        return INTS
    if isinstance(t, LayoutType):
        return [w for w in words if w and rop_eval.is_pointer_space(CX, w)]
    if isinstance(t, ScalarType) and t.scalar is Scalar.Size:
        # What a row such as val.TagIndex asserts of its operand
        return [-1, 0, 1, 5, 2**40]
    return value_pool(t, words)


def variables(program, term, found):
    "Each variable of a pattern with the type of the slot it fills"
    if not isinstance(term, PatternApp):
        return found
    params = (
        [p.type for p in program.externs[term.op].params]
        if term.op in program.externs
        else [None] * len(term.args)
    )
    for arg, t in zip(term.args, params):
        if isinstance(arg, PatternVar):
            found.setdefault(arg.name, t)
        else:
            variables(program, arg, found)
    return found


def holds_cond(cond, env):
    if isinstance(cond, FactCond):
        f = cond.fact
        return rop_eval.holds(CX, f.fact, env[f.subjects[0]], f.type_arg)
    if isinstance(cond, ConstCond):
        v = env[cond.var]
        if cond.op == "const":
            return True
        if cond.op == "==":
            return v == cond.value
        if cond.op == "!=":
            return v != cond.value
        if cond.op == ">=":
            return v >= cond.value
        if cond.op == "<=":
            return v <= cond.value
        if cond.op == ">":
            return v > cond.value
        if cond.op == "<":
            return v < cond.value
        raise AssertionError(cond.op)
    if isinstance(cond, RepCond):
        if cond.rep == "Bool":
            return env[cond.var] in (0, 1)
        if cond.rep == "F64":
            return isinstance(env[cond.var], float)
        return isinstance(env[cond.var], int)
    if isinstance(cond, NonNegCond):
        return isinstance(env[cond.var], int) and rop_eval.s64(env[cond.var]) >= 0
    return env[cond.a] == env[cond.b]


def differ(program, rule, words):
    """The samples of a rule's pattern whose result is not the pattern's
    value; how many samples matched"""
    slots = variables(program, rule.pattern, {})
    names = sorted(slots)
    matched, bad = 0, []
    for values in itertools.product(*(pool(slots[n], words) for n in names)):
        env = dict(zip(names, values))
        try:
            if not all(holds_cond(c, env) for c in rule.conds):
                continue
            want = value(program, rule.pattern, env, True)
            got = value(program, rule.result, env, False)
        except NoMatch:
            continue
        matched += 1
        same = (
            rop_eval.u64(want) == rop_eval.u64(got)
            if isinstance(want, int) and isinstance(got, int)
            else same_value(want, got)
        )
        if not same:
            bad.append((env, want, got))
    return matched, bad


class RuleDifferential(unittest.TestCase):
    """A pattern rule rewrites an instruction to a value that the build
    computes alike: the left side and the right side on values of the
    pattern's variables, by the models and the build's rows"""

    @classmethod
    def setUpClass(cls):
        cls._keep = []
        index_base = K("Py_INDEX_BASE")
        cls.words = [*make_words(cls._keep), index_base, index_base | 5]

    def test_every_rule_of_the_build_computes_alike(self):
        for rule in rop_rules.rules_of(PROGRAM):
            if not isinstance(rule, RewriteRule):
                continue
            with self.subTest(rule=rule.name):
                matched, bad = differ(PROGRAM, rule, self.words)
                self.assertGreater(matched, 0)
                self.assertEqual(bad, [])

    def program_with(self, text):
        extra = rop_syntax.parse(text, "extra.rop")
        program = rop_check.check([*PROGRAM.files, extra])
        self.assertEqual(rop_rules.check(program), ())
        return program, [d for d in extra.decls]

    def test_algebraic_rules_of_the_form_compute_alike(self):
        program, rules = self.program_with(
            "rule demo_add_zero in fold\n  arith.Add(%x, %k) when %k == 0\n  => %x;\n"
            "rule demo_sub_self in fold\n  arith.Sub(%x, %y) when %x == %y\n  => 0;\n"
            "rule demo_xor_self in fold\n  arith.Xor(%x, %y) when %x == %y\n  => 0;\n"
            "rule demo_mul_one in fold\n  arith.Mul(%k, %x) when %k == 1\n  => %x;\n"
        )
        for rule in rules:
            with self.subTest(rule=rule.name):
                matched, bad = differ(program, rule, self.words)
                self.assertGreater(matched, 0)
                self.assertEqual(bad, [])

    def test_a_wrong_rule_is_caught(self):
        program, (rule,) = self.program_with(
            "rule wrong in fold\n  arith.Add(%x, 1)\n  => %x;\n"
        )
        matched, bad = differ(program, rule, self.words)
        self.assertGreater(matched, 0)
        self.assertEqual(len(bad), matched)


if __name__ == "__main__":
    unittest.main()

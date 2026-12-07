"""Facts: their declarations, what they imply, and what holds where.

Every fact is a `fact` declaration in Python/register_ops/lib/facts.rop
(pyjit/design/jit.md 3.2): a predicate over fields, a tag test of the word,
or a context fact that selection evidence states (no body).  A declaration
gives the fact's subjects, its type parameter, the facts it implies
(`implies(...)`) and, through the fields its definitions read, the writes
that kill it (rop_layouts.kill_fields).

The verifier (rop_verify) records the facts in force at every program
point of every graph it walks; the lowering (rop_cgen, and later the trace
templates) reads them through `PointFacts`, so the facts a lowering relies
on are the facts the verifier proved, kills included.
"""

from collections.abc import Iterable, Mapping
from dataclasses import dataclass, field

from rop_catalog import BuiltinType, Select
from rop_model import FactDecl, FactUse


# The facts that the generator's own rules name.  Each is declared in
# lib/facts.rop (rop_verify.named_facts).
PRESENT = "val.Present"
IS_OBJECT = "val.IsObject"
IS_INLINE_INT = "val.IsInlineInt"
IS_INLINE_FLOAT = "val.IsInlineFloat"
IS_INLINE_NUMBER = "val.IsInlineNumber"
IS_TAGGED_INDEX = "val.IsTaggedIndex"
INT_OUTSIDE_INLINE = "val.IntOutsideInline"
NOT_NAN = "val.NotNaN"
IMMORTAL = "val.Immortal"
IS_EXACT = "obj.IsExact"
COMPACT_ASCII = "obj.CompactAscii"
EXACT_ANY_SET = "obj.ExactAnySet"
EXACT_ANY_DICT = "obj.ExactAnyDict"
ITER_SELF = "obj.IterSelf"
ITER_BY_INDEX = "obj.IterByIndex"
HAS_ITERNEXT_VALUE = "obj.HasIternextValue"
IS_EXCEPTION = "obj.IsException"
TYPE_IS = "obj.TypeIs"
HAS_VALUES = "obj.HasValues"
SHAPE_IS = "obj.ShapeIs"
SLOT_FILLED = "obj.SlotFilled"
SLOT_VACANT = "obj.SlotVacant"
UNICODE_KEYS = "obj.UnicodeKeys"
ENTRY_IN = "obj.EntryIn"
SHAPE_READ = "fb.ShapeRead"
VALUES_RECIPE = "fb.ValuesRecipe"
MANAGED_DICT_RECIPE = "fb.ManagedDictRecipe"
HAS_SPACE = "frame.Space"
INSTRUMENTED = "instrumented"
GENERATOR_FRAME = "generator_frame"
THREAD_FRAME = "thread_frame"
ENTRY_FRAME = "entry_frame"
VACANT_SCRATCH = "vacant_scratch"
INTERRUPTIBLE = "interruptible"
JIT_ON = "jit_on"
NAMED = frozenset((
    PRESENT, IS_OBJECT, IS_INLINE_INT, IS_INLINE_FLOAT, IS_INLINE_NUMBER, IS_TAGGED_INDEX,
    INT_OUTSIDE_INLINE, NOT_NAN, IMMORTAL, IS_EXACT, COMPACT_ASCII, EXACT_ANY_SET, EXACT_ANY_DICT,
    ITER_SELF, ITER_BY_INDEX, HAS_ITERNEXT_VALUE, IS_EXCEPTION, TYPE_IS, HAS_VALUES, SHAPE_IS, SLOT_FILLED, SLOT_VACANT,
    UNICODE_KEYS, ENTRY_IN, SHAPE_READ, VALUES_RECIPE, MANAGED_DICT_RECIPE, HAS_SPACE,
    INSTRUMENTED, GENERATOR_FRAME, THREAD_FRAME, ENTRY_FRAME, VACANT_SCRATCH, INTERRUPTIBLE,
    JIT_ON))

# The facts each select item states at the arm's entry, and their subjects:
# an environment name, the family operand of that name, or OPTIONAL, which
# stands for each of the family's Maybe<Src> operands.  The other items
# choose a body and state no fact.
OPTIONAL = "*optional"
SELECT_FACTS: Mapping[Select, tuple[tuple[str, str], ...]] = {
    Select.thread_frame: ((THREAD_FRAME, "frame"),),
    Select.generator_frame: ((GENERATOR_FRAME, "frame"),),
    Select.entry_frame: ((ENTRY_FRAME, "frame"),),
    Select.vacant_scratch: ((VACANT_SCRATCH, "frame"),),
    Select.interruptible: ((INTERRUPTIBLE, "site"),),
    Select.jit_on: ((JIT_ON, "thread"),),
    Select.bound: ((PRESENT, "local"),),
    Select.present: ((PRESENT, OPTIONAL),),
}

# The facts of a value that owns no reference count: an inline number, or
# an immortal object.  Clearing its home retires it.
UNCOUNTED = frozenset({
    (IS_INLINE_INT, None), (IS_INLINE_FLOAT, None), (IS_INLINE_NUMBER, None),
    (IMMORTAL, None),
    (IS_EXACT, BuiltinType.bool), (IS_EXACT, BuiltinType.NoneType),
})


def fact_text(fact: str, type_arg: BuiltinType | None, subjects: Iterable[str]) -> str:
    """A use of a fact as written: `obj.IsExact(v, int)`, `thread_frame(frame)`"""
    args = list(subjects) + ([type_arg.name] if type_arg else [])
    return f"{fact}({', '.join(args)})"


@dataclass(frozen=True, slots=True)
class FactT:
    """A fact of value identities (canonical names)."""
    fact: str
    type_arg: BuiltinType | None
    subjects: tuple[str, ...]

    def text(self) -> str:
        return fact_text(self.fact, self.type_arg, self.subjects)


Declarations = Mapping[str, tuple[FactDecl, ...]]


def implied(decls: Declarations, f: FactT) -> set[FactT]:
    """f and every fact its declarations imply, transitively.  An
    implication `unless inline(T)` does not hold when the type argument may
    be an inline word (BuiltinType.inline)."""
    out = {f}
    todo = [f]
    while todo:
        g = todo.pop()
        for d in decls.get(g.fact, ()):
            names = dict(zip((p.name for p in d.params), g.subjects))
            for imp in d.implies:
                if imp.unless_inline and g.type_arg is not None and g.type_arg.inline:
                    continue
                use = imp.fact
                new = FactT(use.fact, use.type_arg, tuple(names.get(s, s) for s in use.subjects))
                if new not in out:
                    out.add(new)
                    todo.append(new)
    return out


# A program point of a graph: a block's label and the index of a statement
# (its terminator after the last), then the index within each cf.Each body
Point = tuple[str, tuple[int, ...]]


@dataclass(frozen=True)
class PointFacts:
    """The facts the verifier proved before one statement, closed under
    their implications, and the value identity each name stands for"""
    facts: frozenset[FactT] = frozenset()
    alias: Mapping[str, str] = field(default_factory=dict)

    def canonical(self, name: str) -> str:
        while name in self.alias:
            name = self.alias[name]
        return name

    def holds(self, fact: str, name: str, type_arg: BuiltinType | None = None) -> bool:
        return FactT(fact, type_arg, (self.canonical(name),)) in self.facts

    def uncounted(self, name: str) -> bool:
        """The value owns no count (UNCOUNTED)"""
        subject = (self.canonical(name),)
        return any((f.fact, f.type_arg) in UNCOUNTED for f in self.facts
                   if f.subjects == subject)

    def renamed(self, names: Mapping[str, str]) -> "PointFacts":
        """The same facts, each name `n` written `names[n]`"""
        def one(n: str) -> str:
            return names.get(n, n)
        return PointFacts(
            frozenset(FactT(f.fact, f.type_arg, tuple(one(s) for s in f.subjects))
                      for f in self.facts),
            {one(k): one(v) for k, v in self.alias.items()})


NO_FACTS = PointFacts()


@dataclass(frozen=True)
class GraphFacts:
    """The facts at each point of one arm's or macro's graph"""
    points: Mapping[Point, PointFacts]

    def at(self, point: Point) -> PointFacts:
        return self.points.get(point, NO_FACTS)


def check_uses(decls: Declarations, uses: Iterable[FactUse]) -> Iterable[tuple[FactUse, str]]:
    """Each use of an undeclared fact, or with the wrong number of subjects
    or type arguments, and why"""
    for u in uses:
        d = decls.get(u.fact)
        if not d:
            yield u, f"{u.fact} is not a declared fact (lib/facts.rop)"
            continue
        if bool(d[0].type_params) != (u.type_arg is not None):
            yield u, (f"{u.fact} names a builtin type last" if d[0].type_params
                      else f"{u.fact} takes no type argument")
        n = len(d[0].params)
        if len(u.subjects) != n:
            yield u, f"{u.fact} takes {n} subject{'s' if n != 1 else ''}, not {len(u.subjects)}"

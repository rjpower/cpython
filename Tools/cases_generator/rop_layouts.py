"""Layouts, their C binding, and facts as predicates over their fields.

A `layout` declaration (lib/layouts.rop) names a C struct and the fields
that bodies read and write, each bound to a C member (jit.md §3.1).  This
module resolves the declarations into a `Layouts` table and checks them
(parents, field kinds, destructor classes, feedback roles); it says which
layout a value's type proves and what type a field operation yields; it
prints the C of a member access and the static asserts that bind each
field to its member.

A `fact` declaration defines a catalogue fact as a predicate over fields:
a body of pure operations that exits with a Bool.  `fact_term` evaluates
such a body, or a `test` macro's, to a normalised term, so the verifier
can check that a test computes its fact; `kill_fields` derives from a
definition the fields whose writes kill the fact (jit.md §3.2).
"""

from collections.abc import Callable, Iterable, Mapping
from dataclasses import dataclass, field
from typing import Union

import rop_facts
from rop_catalog import (BuiltinType, DeallocKind, Derive, Handle, Keeps, LayoutRole,
                         Mutability, Scalar, Schema, SchemaCtor, Wrap)
from rop_model import (FB_LOAD, TYPE_OBJECT, RESULT_CASE, ArrayKind, BoolLit, Branch, Call, Exit,
                       Operand, FactDecl, FieldRef, FieldType, Goto, Graph, HandleType,
                       InlineKind, Layout, LayoutField, LayoutRef, LayoutType, Let, Macro,
                       Name, Nat, PtrKind, ScalarType, SchemaType, SrcSpan, Type, WordKind,
                       WrapType, GuardedKind)

# The root layout: every object (plain `Obj`) proves it
OBJECT = "Object"
# The layouts that the handles of the C structs they point to prove
HANDLE_LAYOUTS = {Handle.Obj: OBJECT, Handle.Frame: "Frame", Handle.NewFrame: "Frame",
                  Handle.DeadFrame: "Frame", Handle.Thread: "Thread"}

# The built-in field operations (jit.md §4.3)
LOAD_FIELD = "obj.LoadField"
STORE_FIELD = "obj.StoreField"
# The store into a field of an unescaped allocation, which holds nothing yet
INIT_FIELD = "obj.InitField"
# A recipe value from its fields: `fb.MakeRecipe {L.f = %v, ...}`
MAKE_RECIPE = "fb.MakeRecipe"
AS = "obj.As"
# The inline values behind an object, at its type's basic size: a typed view
# that a values recipe of the object's type admits
INLINE_VALUES = "obj.InlineValues"
# Entry i of unicode keys k, after the index table: `obj.UnicodeEntry %k, %i`,
# which obj.UnicodeKeys(k) and obj.EntryIn(k, i) admit
UNICODE_ENTRY = "obj.UnicodeEntry"
# Entry i of general keys k, after the index table: `obj.GeneralEntry %k, %i`,
# which obj.EntryIn(k, i) admits
GENERAL_ENTRY = "obj.GeneralEntry"
# The dictionary in an object's managed dictionary pointer, 0 when it has
# none: `obj.ManagedDict %o`, which a managed-dict recipe of o's type admits
MANAGED_DICT = "obj.ManagedDict"
# The ordered compares of two integer scalars, by the C type they compare as
# and the C operator: Lt and Le signed (their operands are signed, or unsigned
# and narrower than 64 bits), LtU unsigned
ORDERED = {"arith.Lt": ("int64_t", "<"), "arith.Le": ("int64_t", "<="),
           "arith.LtU": ("uint64_t", "<")}
COMPARES = frozenset(("arith.Eq", "arith.Ne", *ORDERED))
# The integer operations of two scalars, by their C operator; the result has
# the let's type, to which both operands convert.  The domains
# (rop_check.type_of_arith, which refuses the rest; the backend and the trace
# folder compute in 64-bit registers):
# - BITWISE: any integer type, and Scaled51, whose scale they keep; they
#   never leave the width of the extended operands;
# - WRAPPING: a 64-bit result (I64, U64, Size), modulo 2**64, which the C
#   lowering computes through uint64_t; Add or Sub of the constant 0 is a
#   conversion to any integer type;
# - SHIFTS: a 64-bit result and a constant count in 0..63; Shr is arithmetic
#   on I64, ShrU is logical unsigned on I64/U64/Size.
ARITH = {"arith.Add": "+", "arith.Sub": "-", "arith.Mul": "*", "arith.And": "&",
         "arith.Or": "|", "arith.Xor": "^", "arith.Shl": "<<", "arith.Shr": ">>",
         "arith.ShrU": ">>"}
CAST = "arith.Cast"
# Raw memory dialect (machine.rop mem.Load*/Store*/Prefetch)
MEM_LOADS = {
    "mem.Load8": (1, "uint8_t", "u8"),
    "mem.Load16": (2, "uint16_t", "u16"),
    "mem.Load32": (4, "uint32_t", "u32"),
    "mem.Load64": (8, "uint64_t", "u64"),
}
MEM_STORES = {
    "mem.Store8": (1, "uint8_t", "u8"),
    "mem.Store16": (2, "uint16_t", "u16"),
    "mem.Store32": (4, "uint32_t", "u32"),
    "mem.Store64": (8, "uint64_t", "u64"),
}
MEM_PREFETCH = "mem.Prefetch"
MEM_OPS = frozenset((*MEM_LOADS, *MEM_STORES, MEM_PREFETCH))
BITWISE = frozenset(("arith.And", "arith.Or", "arith.Xor"))
WRAPPING = frozenset(("arith.Add", "arith.Sub", "arith.Mul"))
SHIFTS = frozenset(("arith.Shl", "arith.Shr", "arith.ShrU"))
# The builtin operations whose result does not depend on the order of the
# operands: a rule's pattern matches them in either order (rop_rules)
COMMUTATIVE = frozenset(("arith.Add", "arith.Mul", "arith.And", "arith.Or", "arith.Xor",
                         "arith.Eq", "arith.Ne"))


@dataclass(frozen=True)
class SlotView:
    """A word of an instance at the byte offset that an attribute recipe
    recorded for the instance's type: `op %o, %r`.  `admits` are the facts,
    over the object `o` and the recipe `r`, that make the access legal;
    `result` the type a load yields; `c` its C, of the object and the
    recipe's offset."""
    result: Type
    admits: tuple[tuple[str, tuple[str, ...]], ...]
    c: str


SLOT_ALIAS = "Slot.*"
_MAYBE_B = WrapType(Wrap.Maybe, HandleType(Handle.B))
_TYPE_IS = (rop_facts.TYPE_IS, ("o", "r"))
_WORD = "PyValue_Borrow(*_PyObject_ValueSlot((PyObject *)({o}), {off}))"
_POINTER = "(*(PyObject **)((char *)({o}) + {off}))"
SLOT_VIEWS = {
    # An inline value: its slot is live while the values are valid
    "obj.ValueSlot": SlotView(_MAYBE_B, (_TYPE_IS, (rop_facts.HAS_VALUES, ("o",))), _WORD),
    # An inline value that the shape of a shape read names filled
    "obj.FilledSlot": SlotView(HandleType(Handle.B), (
        _TYPE_IS, (rop_facts.SHAPE_IS, ("o", "r")), (rop_facts.SHAPE_READ, ("r",))), _WORD),
    # A __slots__ member: a value word in the instance
    "obj.MemberSlot": SlotView(_MAYBE_B, (_TYPE_IS,), _WORD),
    # An object member (_Py_T_OBJECT): a PyObject * in the instance, 0 when empty
    "obj.PointerSlot": SlotView(LayoutType(OBJECT), (_TYPE_IS,), _POINTER),
    # The instance dictionary pointer, at the recipe's offset from the managed
    # dictionary's: an acquire load, as the dictionary is published with a
    # release store
    "obj.DictPointer": SlotView(LayoutType(OBJECT), (_TYPE_IS,), (
        "FT_ATOMIC_LOAD_PTR_ACQUIRE(*(PyObject **)((char *)({o}) + MANAGED_DICT_OFFSET "
        "+ {off}))")),
}


@dataclass(frozen=True)
class SlotStore:
    """A store of x into the inline value at the recipe's offset:
    `op %o, %r, %x`, which takes x.  `admits` and `result` are as for a
    SlotView; `c` is of the object, the offset and x."""
    result: Type
    admits: tuple[tuple[str, tuple[str, ...]], ...]
    c: str


_SLOT = "_PyObject_ValueSlot((PyObject *)({o}), {off})"
SLOT_STORES = {
    # A filled inline value: the old owner comes back
    "obj.StoreFilledSlot": SlotStore(HandleType(Handle.O), (
        _TYPE_IS, (rop_facts.SLOT_FILLED, ("o", "r"))),
        f"_PyValueSlot_ExchangeFilled({_SLOT}, {{x}})"),
    # A vacant inline value
    "obj.FillSlot": SlotStore(ScalarType(Scalar.Unit), (
        _TYPE_IS, (rop_facts.SLOT_VACANT, ("o", "r"))), f"_PyValueSlot_Fill({_SLOT}, {{x}})"),
    # An inline value, filled or not: the old owner, if any, comes back
    "obj.StoreValueSlot": SlotStore(WrapType(Wrap.Maybe, HandleType(Handle.O)), (
        _TYPE_IS, (rop_facts.HAS_VALUES, ("o",))), f"_PyValueSlot_Exchange({_SLOT}, {{x}})"),
    # A __slots__ member, filled or not
    "obj.StoreMemberSlot": SlotStore(WrapType(Wrap.Maybe, HandleType(Handle.O)), (
        _TYPE_IS,), f"_PyValueSlot_Exchange({_SLOT}, {{x}})"),
}

FIELD_OPS = (frozenset((LOAD_FIELD, STORE_FIELD, INIT_FIELD, MAKE_RECIPE, AS, FB_LOAD,
                        TYPE_OBJECT, INLINE_VALUES, UNICODE_ENTRY, GENERAL_ENTRY, MANAGED_DICT,
                        CAST, *SLOT_VIEWS, *SLOT_STORES))
             | COMPARES | frozenset(ARITH) | MEM_OPS)
# The typed views: no operation, the value's own identity.  `val.AsObject`
# is a row of lib/val.rop (the untyped view of a word as an object).  A fact
# term names a field by its layout, so a computed view (obj.InlineValues)
# also stands for its object there.
VIEWS = frozenset((AS, CAST, "val.AsObject", INLINE_VALUES))


@dataclass(frozen=True)
class Layouts:
    """The declared layouts by name, and the fact definitions by fact"""
    by_name: Mapping[str, Layout]
    facts: Mapping[str, tuple[FactDecl, ...]] = field(default_factory=dict)

    def ancestors(self, name: str) -> list[str]:
        """name, its parent, its parent's parent, ...; stops at a cycle or an
        unknown parent"""
        out: list[str] = []
        cur: str | None = name
        while cur is not None and cur in self.by_name and cur not in out:
            out.append(cur)
            cur = self.by_name[cur].parent
        return out

    def field(self, layout: str, name: str) -> LayoutField | None:
        """The field `name` that layout itself declares"""
        lay = self.by_name.get(layout)
        if lay is None:
            return None
        return next((f for f in lay.fields if f.name == name), None)

    def field_of(self, path: str) -> LayoutField | None:
        layout, _, name = path.partition(".")
        return self.field(layout, name)

    def proves(self, t: Type | None, layout: str) -> bool:
        """Whether a value of type t is a pointer to a struct of layout"""
        if isinstance(t, HandleType):
            return HANDLE_LAYOUTS.get(t.handle) == layout
        return isinstance(t, LayoutType) and layout in self.ancestors(t.layout)

    def role(self, schema: Schema, role: LayoutRole) -> Layout | None:
        return next((x for x in self.by_name.values()
                     if x.schema is schema and x.role is role), None)

    def of_schema_type(self, t: SchemaType) -> Layout | None:
        """The layout an `fb.Load` of a Fb<S> or Recipe<S> value reads"""
        if not isinstance(t.schema, Schema):
            return None
        if t.ctor is SchemaCtor.Fb:
            return self.role(t.schema, LayoutRole.entry)
        if t.ctor is SchemaCtor.Recipe:
            return self.role(t.schema, LayoutRole.recipe)
        return None

    def of_exact(self, t: BuiltinType) -> Layout | None:
        return next((x for x in self.by_name.values() if x.exact is t), None)


def layouts_of(decls: Iterable[object]) -> Layouts:
    by_name: dict[str, Layout] = {}
    facts: dict[str, list[FactDecl]] = {}
    for d in decls:
        if isinstance(d, Layout):
            by_name.setdefault(d.name, d)
        elif isinstance(d, FactDecl):
            facts.setdefault(d.fact, []).append(d)
    return Layouts(by_name, {k: tuple(v) for k, v in facts.items()})


# Checks of the declarations

def owned(kind: FieldType) -> bool:
    """A field the struct owns: an owner word, an owning pointer, or an
    array of owner words (which the struct also frees)"""
    if isinstance(kind, WordKind):
        return kind.owned
    if isinstance(kind, PtrKind):
        return kind.own or (isinstance(kind.to, ArrayKind) and owned(kind.to.element))
    if isinstance(kind, InlineKind):
        return isinstance(kind.of, ArrayKind) and owned(kind.of.element)
    return False


def kind_layouts(kind: FieldType) -> list[str]:
    if isinstance(kind, PtrKind) and isinstance(kind.to, LayoutRef):
        return [kind.to.name]
    if isinstance(kind, InlineKind) and isinstance(kind.of, LayoutRef):
        return [kind.of.name]
    return []


def check_layouts(layouts: Layouts, report: Callable[[SrcSpan, str, str], None]) -> None:
    exacts: dict[BuiltinType, str] = {}
    roles: dict[tuple[Schema, LayoutRole], str] = {}
    for lay in layouts.by_name.values():
        name = lay.name
        if lay.parent is not None and lay.parent not in layouts.by_name:
            report(lay.span, name, f"layout {name} : {lay.parent}: no layout {lay.parent}")
        chain = layouts.ancestors(name)
        last = layouts.by_name[chain[-1]].parent
        if last is not None and last in chain:
            report(lay.span, name, f"layout {name}: its parents form a cycle")
        inherited = {f.name: a for a in chain[1:] for f in layouts.by_name[a].fields}
        seen: set[str] = set()
        for f in lay.fields:
            if f.name in seen:
                report(f.span, name, f"field {name}.{f.name} is declared twice")
            elif f.name in inherited:
                report(f.span, name, f"field {name}.{f.name}: {inherited[f.name]} declares "
                       f"{f.name}")
            seen.add(f.name)
            for ref in kind_layouts(f.kind):
                if ref not in layouts.by_name:
                    report(f.span, name, f"field {name}.{f.name}: no layout {ref}")
            if f.keeps and f.mutability is Mutability.init:
                report(f.span, name, f"field {name}.{f.name}: an init field is never "
                       "written after publication; keeps(...) says nothing")
            if Keeps.static in f.keeps and not (isinstance(f.kind, PtrKind)
                                                and f.kind.to == LayoutRef("Type")):
                report(f.span, name, f"field {name}.{f.name}: keeps(static) is of a "
                       "Ptr<Type> field")
            if f.mutability is Mutability.acquire and (
                    atomic_macro(f.kind, "LOAD", "ACQUIRE") is None
                    or atomic_macro(f.kind, "STORE", "RELEASE") is None):
                report(f.span, name, f"field {name}.{f.name}: an acquire field is a pointer "
                       "or a Size, which have acquire loads and release stores")
            if f.cast is not None:
                check_cast(layouts, name, f, report)
            check_derive(layouts, name, f, report)
        if lay.exact is not None:
            if lay.exact in exacts:
                report(lay.span, name, f"exact({lay.exact.name}) is {exacts[lay.exact]}'s")
            exacts.setdefault(lay.exact, name)
            if OBJECT not in chain:
                report(lay.span, name, f"layout {name} exact({lay.exact.name}): an exact "
                       f"type proves an object layout; {name} does not descend from Object")
        if lay.view is not None and lay.parent is None:
            report(lay.span, name, f"layout {name} view({lay.view}): a view "
                   "narrows a parent layout")
        if lay.view is not None and lay.view not in layouts.facts:
            report(lay.span, name, f"layout {name} view({lay.view}): {lay.view} is not a "
                   "declared fact (lib/facts.rop)")
        if lay.role is not None:
            assert lay.schema is not None
            key = (lay.schema, lay.role)
            if key in roles:
                report(lay.span, name, f"{lay.role.value}({lay.schema.value}) is "
                       f"{roles[key]}'s")
            roles.setdefault(key, name)
            if lay.parent is not None or lay.dealloc is not None:
                report(lay.span, name, f"feedback layout {name} has no parent and no "
                       "destructor")
        check_dealloc(lay, report)
        for f in lay.alloc_sets:
            got = next(((a, g) for a in layouts.ancestors(name)
                        for g in layouts.by_name[a].fields if g.name == f), None)
            if got is None or got[1].mutability is not Mutability.init or not (
                    isinstance(got[1].kind, ScalarType)):
                report(lay.span, name, f"layout {name} alloc(... sets({f})): the allocator "
                       f"sets a scalar init field of {name} or an ancestor from its size")


def allocator_sets(layouts: Layouts, layout: str) -> frozenset[str]:
    """The init fields (`L.f`) an allocation of layout starts with set:
    those its `alloc(SYM sets(...))` names, by the layout that declares each"""
    return frozenset(f"{a}.{f}" for f in layouts.by_name[layout].alloc_sets
                     for a in layouts.ancestors(layout)
                     if any(g.name == f for g in layouts.by_name[a].fields))


# The layout of a frame, whose every field states how it derives for a
# virtual frame (rop_catalog.Derive), and the layout a `via` field is of
FRAME_LAYOUT = "Frame"
VIA_LAYOUT = "Function"


def check_derive(layouts: Layouts, name: str, f: LayoutField,
                 report: Callable[[SrcSpan, str, str], None]) -> None:
    """`virtual(...)`: how a Frame field derives for a virtual frame (a field
    without one is an escape); elsewhere only `link`, a field a frame's
    enter writes, or `arena`, the thread's arena top; `via` names a field of
    a Function"""
    where = f"field {name}.{f.name}"
    if f.derive is None:
        # A Frame field without one is an escape: a read of it materializes
        return
    if name != FRAME_LAYOUT and f.derive not in (Derive.link, Derive.arena):
        report(f.span, name, f"{where}: virtual({f.derive.value}) is of a frame field; "
               "another layout's field is only a link or the arena")
    if f.derive is Derive.via:
        lay, _, field = (f.derive_via or "").partition(".")
        target = layouts.by_name.get(lay)
        if lay != VIA_LAYOUT or target is None or field not in {g.name for g in target.fields}:
            report(f.span, name, f"{where}: virtual(via({f.derive_via})) names no field of "
                   f"{VIA_LAYOUT}")


def check_cast(layouts: Layouts, name: str, f: LayoutField,
               report: Callable[[SrcSpan, str, str], None]) -> None:
    """`cast(L, "...")`: a typed pointer whose layout descends from L, and
    the invariant that makes the narrower type true"""
    to = f.kind.to if isinstance(f.kind, PtrKind) else None
    if not isinstance(to, LayoutRef):
        report(f.span, name, f"field {name}.{f.name}: cast(...) is of a Ptr<L> field")
        return
    if f.cast == to.name or f.cast not in layouts.ancestors(to.name):
        report(f.span, name, f"field {name}.{f.name}: cast({f.cast}, ...): {f.cast} is not "
               f"an ancestor of {to.name}")
    if not f.invariant.strip():
        report(f.span, name, f"field {name}.{f.name}: cast({f.cast}, ...) states the "
               "invariant it relies on")


def check_dealloc(lay: Layout, report: Callable[[SrcSpan, str, str], None]) -> None:
    """jit.md §3.9: `leaf` has no owned field; `owns(...)` lists exactly the
    owned fields"""
    d = lay.dealloc
    own = [f.name for f in lay.fields if owned(f.kind)]
    if d is None:
        if own:
            report(lay.span, lay.name, f"layout {lay.name} owns {', '.join(own)}: "
                   "declare its destructor (dealloc owns(...) or custom(...))")
        return
    if d.kind is DeallocKind.leaf and own:
        report(d.span, lay.name, f"dealloc leaf: {lay.name} owns {', '.join(own)}")
    if d.kind is DeallocKind.owns:
        names = {f.name for f in lay.fields}
        for n in d.fields:
            if n not in names:
                report(d.span, lay.name, f"dealloc owns({n}): {lay.name} has no field {n}")
            elif n not in own:
                report(d.span, lay.name, f"dealloc owns({n}): {lay.name}.{n} is not owned")
        missing = [n for n in own if n not in d.fields]
        if missing:
            report(d.span, lay.name, f"dealloc owns({', '.join(d.fields)}): it does not "
                   f"list the owned {', '.join(missing)}")


# Field operations

def access_type(kind: FieldType, indexed: bool) -> Type | None:
    """The type an obj.LoadField of a field of this kind yields, or None if
    the kind cannot be read that way (an array without an index)"""
    if isinstance(kind, (PtrKind, InlineKind)):
        to = kind.to if isinstance(kind, PtrKind) else kind.of
        if isinstance(to, ArrayKind):
            return element_type(to.element) if indexed else None
        if indexed:
            return None
        # A link to a frame (Frame.previous, Thread.current_frame) is a frame
        return HandleType(Handle.Frame) if frame_link(kind) else LayoutType(to.name)
    if indexed:
        return None
    if isinstance(kind, WordKind):
        return element_type(kind)
    if isinstance(kind, GuardedKind):
        return HandleType(Handle.B)
    return kind


def element_type(e: ScalarType | WordKind) -> Type:
    if isinstance(e, WordKind):
        b = HandleType(Handle.B)
        return WrapType(Wrap.Maybe, b) if e.optional else b
    return e


def element_kind(kind: FieldType, indexed: bool) -> FieldType:
    """The kind of what an access reads or writes: the element of an
    indexed array field, else the field itself"""
    if indexed:
        to = kind.to if isinstance(kind, PtrKind) else kind.of
        assert isinstance(to, ArrayKind)
        return to.element
    return kind


def store_types(kind: FieldType) -> tuple[Type, Type] | None:
    """(the value an obj.StoreField takes, what it yields) for a stored
    element of this kind: an owner word takes an owner and yields the old
    one; a borrow or scalar yields nothing"""
    if isinstance(kind, WordKind):
        if not kind.owned:
            return HandleType(Handle.B), ScalarType(Scalar.Unit)
        o = HandleType(Handle.O)
        return o, WrapType(Wrap.Maybe, o) if kind.optional else o
    if isinstance(kind, (ScalarType, HandleType)):
        return kind, ScalarType(Scalar.Unit)
    if frame_link(kind):
        return HandleType(Handle.Frame), ScalarType(Scalar.Unit)
    return None


def frame_link(kind: FieldType) -> bool:
    """A borrowed pointer to a frame: the frame transitions
    (lib/thread.rop) read and write it as a Frame"""
    return (isinstance(kind, PtrKind) and not kind.own and isinstance(kind.to, LayoutRef)
            and kind.to.name == HANDLE_LAYOUTS[Handle.Frame])


def init_type(kind: FieldType) -> Type | None:
    """The value an obj.InitField of an element of this kind takes: an
    owner for an owner word or an owning pointer, a borrow for a borrowed
    word, the pointer for a typed pointer, the scalar for a scalar"""
    if isinstance(kind, WordKind):
        return HandleType(Handle.O) if kind.owned else HandleType(Handle.B)
    if isinstance(kind, PtrKind) and isinstance(kind.to, LayoutRef):
        return HandleType(Handle.O) if kind.own else LayoutType(kind.to.name)
    if isinstance(kind, (ScalarType, HandleType)):
        return kind
    return None


def required_inits(layouts: Layouts, layout: str) -> list[str]:
    """The `init` fields an allocation of layout sets before it escapes,
    its ancestors' included: each one that obj.InitField sets whole (an
    array is set by element, and not counted)"""
    return [f"{name}.{f.name}" for name in reversed(layouts.ancestors(layout))
            for f in layouts.by_name[name].fields
            if f.mutability is Mutability.init and init_type(f.kind) is not None]


# C binding

SCALAR_CTYPE = {
    Scalar.Bool: "bool", Scalar.U8: "uint8_t", Scalar.U12: "uint16_t", Scalar.U16: "uint16_t",
    Scalar.U24: "uint32_t", Scalar.U32: "uint32_t", Scalar.U64: "uint64_t", Scalar.I8: "int8_t", Scalar.I32: "int32_t",
    Scalar.I64: "int64_t", Scalar.F64: "double", Scalar.Size: "Py_ssize_t",
}

# The relaxed atomic access of an `atomic` field, by the C width of its kind
# (pycore_pyatomic_ft_wrappers.h): plain accesses in the GIL build
ATOMIC_WIDTH = {
    Scalar.U8: "UINT8", Scalar.U16: "UINT16", Scalar.U32: "UINT32",
    Scalar.U64: "UINT64", Scalar.Size: "SSIZE", Scalar.I64: "INT64", Scalar.I8: "INT8",
    Scalar.I32: "INT32",
}


def ctype_of(layouts: Layouts, kind: FieldType | ArrayKind | LayoutRef) -> str:
    """The C type a member of this kind has"""
    if isinstance(kind, ScalarType):
        return SCALAR_CTYPE[kind.scalar]
    if isinstance(kind, HandleType):
        assert kind.handle is Handle.Head
        return "_PyInstr *"
    if isinstance(kind, GuardedKind):
        return "_PyValueGuarded"
    if isinstance(kind, WordKind):
        return "PyValue"
    if isinstance(kind, LayoutRef):
        return layouts.by_name[kind.name].ctype
    if isinstance(kind, PtrKind):
        to = kind.to.element if isinstance(kind.to, ArrayKind) else kind.to
        return ctype_of(layouts, to) + " *"
    assert isinstance(kind, InlineKind) and isinstance(kind.of, LayoutRef)
    return ctype_of(layouts, kind.of)


def member_access(layouts: Layouts, ref: FieldRef, base: str, index: str | None) -> str:
    """The C lvalue of a field: a member access through the C struct of the
    layout that declares it"""
    lay = layouts.by_name[ref.layout]
    f = layouts.field(ref.layout, ref.field)
    assert f is not None
    text = f"(({lay.ctype} *)({base}))->{f.member}"
    return text if index is None else f"{text}[{index}]"


def shared_access(kind: FieldType, op: str) -> str | None:
    """`_Py_atomic_load_*_relaxed` (or `_PyRop_Atomic*U64Relaxed` for U64,
    which binds both unsigned long and unsigned long long across LP64 targets)
    for a `shared` field of this kind, or None for a kind with no relaxed
    access of its width"""
    if isinstance(kind, PtrKind):
        return f"_Py_atomic_{op.lower()}_ptr_relaxed"
    if isinstance(kind, ScalarType) and kind.scalar in ATOMIC_WIDTH:
        if kind.scalar is Scalar.U64:
            return f"_PyRop_Atomic{op.capitalize()}U64Relaxed"
        return f"_Py_atomic_{op.lower()}_{ATOMIC_WIDTH[kind.scalar].lower()}_relaxed"
    return None


# The widths with an acquire load or a release store wrapper
# (pycore_pyatomic_ft_wrappers.h), by operation
ORDERED_WIDTHS = {
    ("LOAD", "ACQUIRE"): frozenset(("PTR", "SSIZE", "UINT64")),
    ("STORE", "RELEASE"): frozenset(("PTR", "SSIZE", "INT8", "UINT8")),
}


def atomic_macro(kind: FieldType, op: str, order: str = "RELAXED") -> str | None:
    """`FT_ATOMIC_LOAD_UINT32_RELAXED` and its kind, or None for a kind
    with no access of that width and order"""
    if isinstance(kind, PtrKind):
        width = "PTR"
    elif isinstance(kind, ScalarType) and kind.scalar in ATOMIC_WIDTH:
        width = ATOMIC_WIDTH[kind.scalar]
    else:
        return None
    if order != "RELAXED" and width not in ORDERED_WIDTHS[op, order]:
        return None
    return f"FT_ATOMIC_{op}_{width}_{order}"


def layout_checks(layouts: Layouts) -> list[str]:
    """The static asserts that bind each field to its C member: its size
    and its C type (an untyped pointer only by size, an array by its
    element), and one offset for aliased members.  The offset of a
    member is C's: a member that does not exist does not compile."""
    out = []
    for lay in layouts.by_name.values():
        for f in lay.fields:
            where = f"layout {lay.name}.{f.name}: {lay.ctype}.{f.member}"
            member = f"(({lay.ctype} *)0)->{f.member}"
            if isinstance(f.kind, InlineKind) and isinstance(f.kind.of, ArrayKind):
                ctype = ctype_of(layouts, f.kind.of.element)
                out.append(f"static_assert(sizeof({member}[0]) == sizeof({ctype}),\n"
                           f"              \"{where} holds {ctype} elements\");")
                continue
            ctype = (ctype_of(layouts, PtrKind(LayoutRef(f.cast))) if f.cast is not None
                     else ctype_of(layouts, f.kind))
            if ctype.startswith("void"):
                out.append(f"static_assert(sizeof({member}) == sizeof(void *),\n"
                           f"              \"{where} is a pointer\");")
                continue
            out.append(f"static_assert(sizeof({member}) == sizeof({ctype}),\n"
                       f"              \"{where} is not the size of {ctype}\");")
            if not isinstance(f.kind, InlineKind) or isinstance(f.kind.of, LayoutRef):
                if ctype == "int64_t":
                    # On LP64, int64_t is long on Linux and long long on Darwin;
                    # the two are distinct C11 types in _Generic, and the sizeof
                    # assert above already enforces 64-bit width.
                    types = "long: 1, long long: 1"
                elif ctype == "uint64_t":
                    types = "unsigned long: 1, unsigned long long: 1"
                else:
                    types = f"{ctype}: 1"
                    if ctype == "int8_t":
                        types += ", char: 1"
                    if isinstance(f.kind, PtrKind):
                        types += f", const {ctype}: 1"
                out.append(f"static_assert(_Generic({member}, {types}, default: 0),\n"
                           f"              \"{where} is not {ctype}\");")
            for m in f.aliases:
                out.append(f"static_assert(offsetof({lay.ctype}, {m}) == "
                           f"offsetof({lay.ctype}, {f.member}),\n"
                           f"              \"{where} does not share its storage with "
                           f"{m}\");")
    return out


# Field alias classes (jit.md §3.6)

# The spelling of "any field of any layout" in a `writes(*)` or `reads(*)`
ANY_FIELD = "*"


def field_covered(declared: Iterable[str], path: str) -> bool:
    """A field `L.f` is in a declared alias class list (`L.f`, `L.*` or `*`)"""
    layout = path.partition(".")[0]
    return any(d == path or d == f"{layout}.*" or d == ANY_FIELD for d in declared)


def meets(written: frozenset[str] | None, fields: frozenset[str]) -> bool:
    """Whether a write of the alias classes `written` (None: every field)
    may write one of `fields`"""
    if not fields:
        return False
    if written is None:
        return True
    return any(field_covered(written, f) for f in fields)


# Facts as predicates over fields

# A term: a normalised value of a fact definition or test body.  Tuples:
# ("arg", name) a parameter, ("type", T) a static type object, ("const", v),
# ("load", base, "L.f", index), ("fb", base, field), ("prim", row, args...),
# ("cmp", op, a, b), ("and", frozenset of conjuncts), ("opaque", text).
Term = tuple


def conjuncts(t: Term) -> frozenset:
    if t == ("const", True):
        return frozenset()
    if t[0] == "and":
        return t[1]
    return frozenset((t,))


def _and(a: Term, b: Term) -> Term:
    return ("and", conjuncts(a) | conjuncts(b))


@dataclass
class Evaluator:
    """Evaluates a body of pure operations to a term.  `macros` expands a
    `-> T` macro called inside; any other call is a pure row (a primitive
    test), whose term is its name and arguments."""
    macros: Mapping[str, Macro]
    # The type parameters of a definition (`fact obj.IsExact<T>`): the builtin
    # type, or None when the definition is read for its fields
    types: Mapping[str, BuiltinType | None] = field(default_factory=dict)

    def expr(self, e: Operand | Call, env: Mapping[str, Term]) -> Term:
        if isinstance(e, Name):
            if e.name in env:
                return env[e.name]
            if e.name in self.types:
                return ("type", self.types[e.name])
            if e.name in BuiltinType.__members__:
                return ("type", BuiltinType[e.name])
            return ("arg", e.name)
        if isinstance(e, (Nat, BoolLit)):
            return ("const", e.value)
        if isinstance(e, Call):
            return self.call(e, env)
        if isinstance(e, FieldRef):
            return ("field", e.path)
        return ("opaque", repr(e))

    def call(self, e: Call, env: Mapping[str, Term]) -> Term:
        args = [self.expr(a, env) for a in e.args]
        if e.callee in VIEWS:
            return args[0]
        if e.callee == LOAD_FIELD:
            ref = e.args[1]
            assert isinstance(ref, FieldRef)
            index = None if ref.index is None else self.expr(ref.index, env)
            return ("load", args[0], ref.path, index)
        if e.callee == FB_LOAD:
            assert isinstance(e.args[1], Name)
            return ("fb", args[0], e.args[1].name)
        if e.callee == TYPE_OBJECT:
            return args[0]
        if e.callee in COMPARES:
            a, b = args
            if e.callee not in ORDERED:
                a, b = sorted((a, b), key=repr)
            return ("cmp", e.callee, a, b)
        m = self.macros.get(e.callee)
        if m is not None and m.graph is not None:
            return self.graph(m.graph, {p.name: a for p, a in zip(m.params, args)})
        return ("prim", e.callee, *args)

    def graph(self, g: Graph, env: Mapping[str, Term]) -> Term:
        blocks = {b.label: b for b in g.blocks}

        def block(label: str, env: dict[str, Term], depth: int) -> Term:
            if depth > len(blocks):
                return ("opaque", "a loop")
            b = blocks[label]
            env = dict(env)
            for s in b.stmts:
                if isinstance(s, Let):
                    env[s.name] = self.expr(s.value, env)
                else:
                    return ("opaque", type(s).__name__)
            t = b.term
            if isinstance(t, Exit) and t.kind == RESULT_CASE and len(t.args) == 1:
                return self.expr(t.args[0], env)
            if isinstance(t, Goto):
                tb = blocks[t.target.label]
                for p, a in zip(tb.params, t.target.args):
                    env[p.name] = self.expr(a, env)
                return block(t.target.label, env, depth + 1)
            if isinstance(t, Branch):
                c = self.expr(t.cond, env)
                yes = edge(t.if_true, env, depth)
                no = edge(t.if_false, env, depth)
                if no == ("const", False):
                    return _and(c, yes)
                if yes == ("const", False):
                    return _and(("not", c), no)
                return ("select", c, yes, no)
            return ("opaque", type(t).__name__)

        def edge(e, env: dict[str, Term], depth: int) -> Term:
            if e.target is None:
                return ("opaque", "miss")
            env = dict(env)
            tb = blocks[e.target.label]
            for p, a in zip(tb.params, e.target.args):
                env[p.name] = self.expr(a, env)
            return block(e.target.label, env, depth + 1)

        return block(g.blocks[0].label, dict(env), 0)


def definition_terms(layouts: Layouts, macros: Mapping[str, Macro], fact: str,
                     subjects: tuple[str, ...], type_arg: BuiltinType | None
                     ) -> list[tuple[FactDecl, frozenset]]:
    """The conjuncts of each definition of a fact, of the subjects named"""
    out = []
    for d in layouts.facts.get(fact, ()):
        if d.graph is None:
            continue
        types = {n: type_arg for n in d.type_params}
        env = {p.name: ("arg", s) for p, s in zip(d.params, subjects)}
        out.append((d, conjuncts(Evaluator(macros, types).graph(d.graph, env))))
    return out




def body_conjuncts(macros: Mapping[str, Macro], m: Macro) -> frozenset:
    """The conjuncts a test macro's body computes, with the tag test that
    each `Obj` or `Obj<L>` parameter passes by its type"""
    assert m.graph is not None
    env = {p.name: ("arg", p.name) for p in m.params}
    return conjuncts(Evaluator(macros).graph(m.graph, env)) | typed_conjuncts(m)


def typed_conjuncts(m: Macro) -> frozenset:
    """The tag tests that m's `Obj` and `Obj<L>` parameters pass by their
    types"""
    return frozenset(("prim", rop_facts.IS_OBJECT, ("arg", p.name)) for p in m.params
                     if p.type == HandleType(Handle.Obj) or isinstance(p.type, LayoutType))


def test_decides(layouts: Layouts, macros: Mapping[str, Macro], m: Macro) -> bool:
    """Whether a test macro's body computes its facts' definitions and
    nothing more, less what its parameters' types state: true exactly when
    every fact holds"""
    body = body_conjuncts(macros, m)
    stated = set(typed_conjuncts(m))
    for f in m.test:
        for _, cs in definition_terms(layouts, macros, f.fact, f.subjects, f.type_arg):
            if cs <= body:
                stated |= cs
    return body <= stated


def term_fields(layouts: Layouts, t: object) -> frozenset[str]:
    """The fields whose writes may change a term: every field it loads,
    except one declared keeps(static) that it compares with a static type
    object (a write never moves it to or from a static type)"""
    if not isinstance(t, tuple) or not t:
        return frozenset()
    if t[0] == "cmp" and t[1] in ("arith.Eq", "arith.Ne"):
        a, b = t[2], t[3]
        for x, y in ((a, b), (b, a)):
            if isinstance(x, tuple) and x[:1] == ("load",) and y[:1] == ("type",):
                f = layouts.field_of(x[2])
                if f is not None and Keeps.static in f.keeps:
                    return term_fields(layouts, x[1]) | term_fields(layouts, x[3])
    out: frozenset[str] = frozenset()
    if t[0] == "load":
        out = frozenset((t[2],))
    elif t[0] == "prim" and t[1] in SLOT_VIEWS:
        out = frozenset((SLOT_ALIAS,))
    for part in t[1:]:
        if isinstance(part, frozenset):
            for p in part:
                out |= term_fields(layouts, p)
        else:
            out |= term_fields(layouts, part)
    return out


def kill_fields(layouts: Layouts, macros: Mapping[str, Macro], fact: str) -> frozenset[str]:
    """The fields a declared fact reads, over every definition: none for a
    test of the word or a fact of the execution context"""
    subjects = tuple(f"s{i}" for i in range(len(layouts.facts[fact][0].params)))
    out: frozenset[str] = frozenset(f for d in layouts.facts[fact] for f in d.reads)
    for _, cs in definition_terms(layouts, macros, fact, subjects, None):
        for c in cs:
            out |= term_fields(layouts, c)
    return out


def test_matches(layouts: Layouts, macros: Mapping[str, Macro], m: Macro, fact: str,
                 subjects: tuple[str, ...], type_arg: BuiltinType | None) -> bool:
    """Whether a test macro's body computes one of the fact's definitions:
    the definition's conjuncts are among the body's (the body may test
    more)"""
    body = body_conjuncts(macros, m)
    return any(cs <= body for _, cs in
               definition_terms(layouts, macros, fact, subjects, type_arg))


"""Interpreter C of register instruction arms (F2).

`lower_arm` turns one checked arm graph into the statements of a handler
body: the arm's function in the tail-calling interpreter
(Python/ceval_evaluator.h).

Operands are decoded from the family's derived encoding, a call lowers
through its extern's C convention (rop_catalog.CONVENTIONS, as data),
`publish` follows each source's local flag, and each exit becomes dispatch,
the error path with its point index, or the family's miss adapter.  The
generated C uses the value API and never `.bits`.
"""

import re
from collections.abc import Container, Iterable, Mapping, Sequence
from dataclasses import dataclass, field, replace

from rop_print import exit_label
from rop_catalog import (CONVENTIONS, ENVIRONMENT_C, AccessMode, LayoutRole, CReturn, RowKind,
                         CSource, CTest, DebtKind, Effect, FieldKind, Handle, Scalar, Schema, SchemaCtor,
                         PcRole, Slot, Wrap)
from rop_check import (ElementRef, arm_elements, operand_tests, refined_lists,
                       is_span_of_sources, graph_calls,
                       proven_finalizer_free_at_publish)
from rop_check import COLD_EXITS, FRAME_ALLOCATE, FRAME_DEPARTED, TAKE_RANGE, GraphInfo, Program, enum_c_name, enum_of_member, expand_debts, fixed_locals, expand_group, group_part_decls, group_parts, is_args
from rop_model import (makes_call, Contract, GuardedKind, Arm, EnumType, BoolLit, Branch, Binding, Block, Call, CallTerm,
                       flat_stmts, reachable, successors, Build, free_threaded_entry,
                       Cases, Debt, Each, Edge, Encoding, Exit, Family, Operand, Extern, Goto, Guard,
                       HandleType, Let, Name, Nat, Null, Param, Placement, Publish,
                       ScalarType, SchemaType, SchemaVar, SpanLit, Target, Type,
                       Returns, WrapType, Freq, term_edges, FieldRef,
                       InlineKind, LayoutRef, LayoutType, PtrKind, WordKind, Macro, Match,
                       MATCH_OTHER,
                       DISCARD, RESULT_CASE)
import rop_facts
import rop_record
from rop_expand import (LOCK, UNLOCK, FlatGraph, Unsupported, flatten, member_constant,
                        value_macro)
import rop_layouts
from rop_layouts import (AS, COMPARES, FB_LOAD, INIT_FIELD, INLINE_VALUES, LOAD_FIELD,
                         MAKE_RECIPE, STORE_FIELD, TYPE_OBJECT,
                         Layouts)
from rop_catalog import BuiltinType, Mutability, TestKind


SCALAR_C = {
    Scalar.Bool: "bool", Scalar.U8: "uint8_t", Scalar.U12: "uint16_t", Scalar.U16: "uint16_t",
    Scalar.U24: "uint32_t", Scalar.U32: "uint32_t", Scalar.U64: "uint64_t", Scalar.I8: "int8_t", Scalar.I32: "int32_t",
    Scalar.I64: "int64_t", Scalar.F64: "double", Scalar.I51: "int64_t",
    Scalar.Scaled51: "int64_t", Scalar.Size: "size_t",
}

# Handles that are a C variable of their own; the rest are tokens that the
# generated C does not carry (an `Err` is the pending exception itself).
HANDLE_C = {
    Handle.B: "PyValueBorrow",
    Handle.O: "PyValue",
    Handle.Obj: "PyObject *",
    Handle.Thread: "PyThreadState *",
    Handle.Frame: "_PyInterpreterFrame *",
    Handle.NewFrame: "_PyInterpreterFrame *",
    Handle.DeadFrame: "_PyInterpreterFrame *",
    Handle.Head: "_PyInstr *",
    # An argument descriptor is the instruction's head: a row reads its
    # count, self role and homes from the head and the operand words
    Handle.Args: "const _PyIRWord *",
    # A name is the code's name object at the operand's index
    # (_PyRop_NameAt); a site, the instruction's head (this_instr)
    Handle.Name: "PyObject *",
    Handle.Site: "_PyInstr *",
}

# Linear tokens that the generated C does not carry as values
TOKENS = frozenset({Handle.Err, Handle.Route})




# The row that is a drain of the finalizer queue (Python/register_ops/calls.rop)
DRAIN_ROW = "frame.DrainFinalizers"
# Explicit branch-observation event emitted only by *.Observed handlers: once
# it has run, this_instr's branch observation is already complete so a
# monitoring reconfiguration inside its callback must not re-fire
# _PyIR_ObserveSwitchBranch() on the handler's trailing IR_BRANCH/DISPATCH.
BRANCH_EVENT_ROW = "frame.BranchEvent"

# The largest operand count that has a close of its own (emit_spend_args):
# the operands of a call word begin in its first operand word, which holds
# IR_OPERANDS_PER_WORD of them
SPEND_ARGS_COUNTS = 4


def drains(x: Extern) -> bool:
    """Whether a call of row x is followed by a drain of the finalizer
    queue (pyjit/design/jit.md 2.5): a runs_python extern, and an extern
    that releases without releases(nodrain), whose deallocations only queue,
    is a drain point where it returns (ROP_LEAF_DRAIN), so that what it
    released is finalized before the word goes on.  A trace tests the queue
    at the same place, and drains at its exit, so that the frame.Disturbed
    guard after a call sees what a finalizer wrote."""
    if x.name == DRAIN_ROW:
        return False
    if Effect.runs_python in x.contract.effect_set:
        return True
    return x.kind is RowKind.extern and any(d.effect is Effect.releases and not d.nodrain
                                            for d in x.contract.effects)


def has_err_case(x: Extern) -> bool:
    """Whether a case of row x carries the pending exception (an Err token)"""
    if isinstance(x.result, Returns):
        return x.result.type == HandleType(Handle.Err)
    return any(p.type == HandleType(Handle.Err) for c in x.result.cases for p in c.params)


def honesty_forbid(x: Extern) -> str | None:
    """The honesty scope of a call of extern x (pycore_honesty.h): the C
    expression of the events its declared effects forbid, None for a row that
    gets no scope.  An extern may run Python if it is `runs_python`, `polls`
    or a release that drains; may allocate if it `allocates` or runs Python;
    may raise if it `raises`, has an Err case, allocates or runs Python, and
    may allocate if it raises, as it builds the exception and its message.  A
    transfer row leaves the word and switches frames: no scope."""
    transfer = x.c is not None and CONVENTIONS[x.c.convention].transfer
    if transfer or Effect.switches_frame in x.contract.effect_set:
        return None
    return honesty_mask(x.contract, has_err_case(x))


def honesty_mask(contract: Contract, err: bool) -> str:
    """The events that a callee with this contract forbids (honesty_forbid):
    a binding's adapter is under its binding macro's"""
    effects = contract.effect_set
    python = bool(effects & {Effect.runs_python, Effect.polls}) or contract.drains
    raises = python or bool(effects & {Effect.allocates, Effect.raises}) or err
    forbid = [f"_PyHonesty_{name}" for name, allowed in
              (("PYTHON", python), ("ALLOC", raises), ("RAISE", raises)) if not allowed]
    return " | ".join(forbid) or "0"


def scoped_call(x: Extern, call: str) -> str:
    """The C expression of a call of extern x under its honesty scope"""
    forbid = honesty_forbid(x)
    if forbid is None:
        return call
    return f'_PyRop_Extern({forbid}, "{x.name}", {call})'


# Rule HT-R1: the effects after which something may read the frame's pc
# (a traceback, f_lineno, tracemalloc, a finalizer, the call protocol)
PC_EFFECTS = frozenset({Effect.allocates, Effect.raises, Effect.releases,
                        Effect.runs_python, Effect.polls, Effect.switches_frame})
# The frame handles: a row that takes one may read or set the pc
FRAME_HANDLES = frozenset({Handle.Frame, Handle.NewFrame, Handle.DeadFrame})
# The exits that leave the word's frame to code that reads its pc
PC_EXITS = frozenset({"raise", "unwind", "enter", "yield", "return", "exit", "redirect"})
# A publication point of the pc, which ArmLowerer.resolve_publish keeps or drops
PUBLISH_MARK = "IR_PUBLISH_IP(); // in "


def row_sets_pc(x: Extern) -> bool:
    """Whether row x may set the frame's pc: it takes the frame (as
    set_origin does) or is a transfer.  Python that a row runs cannot: a
    running frame's pc moves under a debugger only in the observing
    evaluator, which publishes on entry."""
    if x.c is not None and CONVENTIONS[x.c.convention].transfer:
        return True
    return any(isinstance(p.type, HandleType) and p.type.handle in FRAME_HANDLES
               for p in x.params)


def row_reads_pc(x: Extern) -> bool:
    """Rule HT-R1: whether a call of row x is an escape point: it has an
    effect after which the frame's pc may be read, or it may set the pc.  A
    pure extern with no effects is a function of its operands."""
    if not makes_call(x):
        return False
    if x.c is not None and CONVENTIONS[x.c.convention].at_site:
        return False
    return bool(x.contract.effect_set & PC_EFFECTS) or row_sets_pc(x)


# Names the handler's C scope owns
RESERVED = frozenset({
    "frame", "tstate", "next_instr", "ir_word", "opcode", "this_instr",
    "ir_old", "prev_instr",
})


RETURN_C = {
    CReturn.bool: "bool", CReturn.scalar: "int64_t", CReturn.value: "PyValue",
    CReturn.borrow: "PyValueBorrow", CReturn.pointer: "void *",
    CReturn.int_status: "int", CReturn.status_value: "_PyStatusValue",
}

# The result struct of a case_payload function, by its payload's C type
CASE_PAYLOAD_C = {"double": "_PyRopCaseDouble", "int64_t": "_PyRopCaseInt"}


def case_payload_c(x: Extern, layouts: Layouts | None = None) -> str:
    """The C result of a case_payload row: the struct of its payload's type"""
    payload = next((c.params[0].type for c in x.result.cases if c.params), None)
    ctype = proto_type(payload, layouts) if payload is not None else None
    if ctype not in CASE_PAYLOAD_C:
        raise Unsupported(f"{x.name}: no case_payload struct for a payload of {ctype}")
    return CASE_PAYLOAD_C[ctype]


def test_text(test: CTest, returns: CReturn, ret: str) -> str:
    """The C condition under which an outcome's test holds of the result"""
    subject = f"{ret}.status" if returns is CReturn.status_value else ret
    if returns in (CReturn.value, CReturn.borrow):
        null, nonnull = f"PyValue_IsNull({ret})", f"!PyValue_IsNull({ret})"
    else:
        null, nonnull = f"{ret} == NULL", f"{ret} != NULL"
    return {
        CTest.true: ret, CTest.false: f"!{ret}",
        CTest.nonnull: nonnull, CTest.null: null,
        CTest.zero: f"{subject} == 0", CTest.nonzero: f"{subject} != 0",
        CTest.negative: f"{subject} < 0", CTest.positive: f"{subject} > 0",
        CTest.nonnegative: f"{subject} >= 0",
    }[test]


def source_text(source: CSource, ret: str, out: str | None) -> str:
    """The C expression of a payload component; the pending exception is
    not a C value, and its parameter has no variable"""
    match source:
        case CSource.result:
            return ret
        case CSource.value:
            return f"{ret}.value"
        case CSource.nonzero:
            return f"{ret} != 0"
        case CSource.out:
            assert out is not None
            return out
        case CSource.exception | CSource.token:
            return ""


def c_type(t: Type, layouts: Layouts | None = None) -> str | None:
    """The C type of a graph value, None for one that has no C variable;
    a recipe's and an `Obj<L>`'s come from their layouts"""
    if isinstance(t, SchemaType) and t.ctor is SchemaCtor.Recipe:
        layout = layouts.of_schema_type(t) if layouts is not None else None
        return layout.ctype if layout is not None else None
    if isinstance(t, LayoutType):
        lay = layouts.by_name.get(t.layout) if layouts is not None else None
        return f"{lay.ctype} *" if lay is not None else None
    if isinstance(t, ScalarType):
        return SCALAR_C.get(t.scalar)
    if isinstance(t, HandleType):
        return HANDLE_C.get(t.handle)
    if isinstance(t, WrapType) and t.wrap is Wrap.Maybe:
        return c_type(t.arg, layouts)
    if isinstance(t, SchemaType) and t.ctor is SchemaCtor.Candidate:
        return "int"
    if t == WrapType(Wrap.Span, HandleType(Handle.O)):
        return "_PyRopItems"
    if isinstance(t, EnumType):
        # A member that a primitive computes from another operand
        return "uint32_t"
    return None


def inline_rows(program: Program) -> list[Extern]:
    """The rows declared `inline`, in declaration order"""
    return [x for x in program.externs.values() if x.c is not None and x.c.inline]


def entry_struct(layouts: Layouts, schema: object) -> str | None:
    """The C struct of a schema's feedback entry (`layout ... entry(S)`)"""
    if isinstance(schema, SchemaVar):
        # A row over any entry sees its header
        return "_PyFbHeader"
    lay = layouts.role(schema, LayoutRole.entry) if isinstance(schema, Schema) else None
    return lay.ctype if lay is not None else None


def writes_feedback(x: Extern) -> bool:
    return any(a.mode is AccessMode.write for a in x.contract.feedback)


# The effects that write every field of every layout
EVERY_FIELD_EFFECTS = frozenset({Effect.runs_python, Effect.polls, Effect.switches_frame})


def result_aliases(x: Extern) -> bool:
    """Whether extern x returns a borrow, a pointer or a span of items, which
    may point into the object it was passed: the object stays writable
    through the result, so its parameter is not const"""
    if isinstance(x.result, Returns):
        types = [x.result.type]
    else:
        types = [p.type for c in x.result.cases for p in c.params]
    return any(t in (HandleType(Handle.B), HandleType(Handle.Obj)) or value_span(t) is not None
               for t in types)


def writes_layout(x: Extern, layout: str, layouts: Layouts) -> bool:
    """Whether a call of extern x may write through its pointer to `layout`:
    it declares a write of a field of `layout` or of an ancestor of it
    (`L.f`, `L.*`, or `writes()` of every field), sets one of its `init`
    fields, runs Python (which writes every field), or returns an alias of
    the object (result_aliases).  The collector's links, `GcLinks.*`, are a
    field of every object's header."""
    if result_aliases(x) or x.contract.effect_set & EVERY_FIELD_EFFECTS:
        return True
    owners = set(layouts.ancestors(layout)) or {layout}
    if "Object" in owners:
        owners.add("GcLinks")
    if any(f.split(".")[0] in owners for f in x.contract.inits):
        return True
    for e in x.contract.effects:
        if e.effect is not Effect.writes:
            continue
        if not e.fields or any(f.split(".")[0] in owners for f in e.fields):
            return True
    return False


def value_span(t: Type) -> Handle | None:
    """B or O for a value span type (`Span<B>`, `Span<O>`), else None"""
    if (isinstance(t, WrapType) and t.wrap is Wrap.Span and isinstance(t.arg, HandleType)
            and t.arg.handle in (Handle.B, Handle.O)):
        return t.arg.handle
    return None


def span_wrapper(x: Extern) -> str:
    """The C function that gathers the values of the value span of extern x from the
    word's span descriptor and calls the extern"""
    return "_PyRopSpan_" + x.name.replace(".", "_")


def span_params(x: Extern) -> list[Param]:
    return [p for p in x.params if value_span(p.type) is not None]


def result_case_c_type(x: Extern, layouts: Layouts) -> str | None:
    """The C type of the one case payload that a row's C result is, or None"""
    conv = CONVENTIONS[x.c.convention]
    types = {c_type(x.result.cases[i].params[o.payload.index(CSource.result)].type, layouts)
             for i, o in enumerate(conv.outcomes) if CSource.result in o.payload}
    return types.pop() if len(types) == 1 and None not in types else None


def proto_type(t: Type, layouts: Layouts | None = None) -> str | None:
    """The C type of a parameter or result in a prototype: c_type's, except
    that a Size crosses a call as the C API's Py_ssize_t"""
    if t == ScalarType(Scalar.Size):
        return "Py_ssize_t"
    if isinstance(t, WrapType) and t.wrap is Wrap.Maybe:
        return proto_type(t.arg, layouts)
    return c_type(t, layouts)


def c_signature(x: Extern, layouts: Layouts, opaque: str | None = None,
                wrapper: bool = False) -> tuple[str, list[str]]:
    """An extern's C signature: the C return type and parameter types of
    its entry point, from its declaration, the way a call passes them
    (c_args).  The generator prints the C prototype and the trace's call
    signature (rop_jit_ops.csig_text) from it.  The C compiler
    checks them against the body.  A feedback entry is const unless the
    row declares a feedback write.  A parameter that has no C type (a name,
    a site, a span) is `opaque` where the caller gives a type for it, as the
    reference evaluator's table does, and an error otherwise."""
    assert x.c is not None
    conv = CONVENTIONS[x.c.convention]
    params = []
    for p in x.params:
        t = p.type
        if isinstance(t, HandleType) and t.handle in TOKENS:
            continue
        if isinstance(t, SchemaType) and t.ctor is SchemaCtor.Ticket:
            continue
        if value_span(t) is not None:
            if wrapper:
                params.append("const _PyRopSpan *")
            elif value_span(t) is Handle.O:
                params += ["PyValue *", "Py_ssize_t"]
            else:
                params += ["const PyValueBorrow *", "Py_ssize_t"]
        elif t in (HandleType(Handle.Src), HandleType(Handle.Local),
                 WrapType(Wrap.Maybe, HandleType(Handle.Src))):
            params.append("PyValue *")
        elif isinstance(t, SchemaType) and t.ctor is SchemaCtor.Fb:
            struct = entry_struct(layouts, t.schema)
            if struct is None:
                raise Unsupported(f"{x.name}: no entry layout for Fb<{t.schema}>")
            params.append(f"{'' if writes_feedback(x) else 'const '}{struct} *")
        elif isinstance(t, LayoutType) and proto_type(t, layouts) is not None:
            # A pointer to a layout that the extern declares no write of is
            # const: the C compiler refuses a body that writes through it
            const = "" if writes_layout(x, t.layout, layouts) else "const "
            params.append(const + proto_type(t, layouts))
        elif proto_type(t, layouts) is not None:
            params.append(proto_type(t, layouts))
        elif opaque is not None:
            params.append(opaque)
        else:
            raise Unsupported(f"{x.name}: parameter {p.name} has no C type for an "
                              "inline row's out-of-line copy")
    # The payload an outcome takes through the last parameter (CSource.out)
    for i, o in enumerate(conv.outcomes):
        if CSource.out in o.payload:
            out_type = x.result.cases[i].params[o.payload.index(CSource.out)].type
            params.append(f"{proto_type(out_type, layouts)} *")
            break
    else:
        # case_index writes the payload of the case it returns through the
        # last parameter
        if (conv.indexed and conv.returns is not CReturn.case_payload
                and isinstance(x.result, Cases)):
            payload = next((c.params[0].type for c in x.result.cases if c.params), None)
            if payload is not None and proto_type(payload, layouts) is not None:
                params.append(f"{proto_type(payload, layouts)} *")
    if conv.returns is CReturn.void:
        ret = "void"
    elif conv.returns in (CReturn.pointer, CReturn.handle):
        if isinstance(x.result, Returns) and proto_type(x.result.type, layouts) is not None:
            ret = proto_type(x.result.type, layouts)
        elif x.result == Returns(HandleType(Handle.Err)):
            # The evaluator's table and a trace call the row for its effect: a
            # result that is only a token of the failure (Err) has no C value
            ret = "void"
        elif isinstance(x.result, Cases) and (r := result_case_c_type(x, layouts)):
            # A pointer or NULL that selects the case (pointer_or_raised): the
            # pointer is the payload of the case that carries it
            ret = r
        else:
            raise Unsupported(f"{x.name}: no C result type for an inline row")
    elif (conv.returns is CReturn.scalar and isinstance(x.result, Returns)
          and proto_type(x.result.type, layouts) is not None):
        # The result's own C type: a double for an F64
        ret = proto_type(x.result.type, layouts)
    elif conv.returns is CReturn.case_payload:
        ret = case_payload_c(x, layouts)
    else:
        ret = RETURN_C[conv.returns]
    return ret, params




def find_spent_retire_pairs(
    blocks: Mapping[str, Block],
    block: Block,
    operands: Mapping[str, object],
    is_span_or_vector,
) -> dict[str, str]:
    """Identify pre-publish spent-operand retirement pairs in `block`:
    `%t = own.Take x : O` whose ONLY use in the entire arm is `own.Close %t`
    before a `frame.Publish` in the same block that retires `spent x` (for a
    scalar `Src` operand `x`).  Returns `{t_name: x_name}` so C and template
    lowering can omit work for statically local or uncounted operands and
    avoid PyValue_DUP on runtime locals."""
    pub_idx = None
    pub = None
    for i, st in enumerate(block.stmts):
        if isinstance(st, Publish):
            pub_idx = i
            pub = st
            break
    if pub is None or pub_idx is None:
        return {}
    spent_set = {
        d.subject for d in expand_debts(pub.debts, operands)
        if d.kind is DebtKind.spent and not is_span_or_vector(d.subject)
    }
    if not spent_set:
        return {}

    # Count uses of every Name across all blocks in the arm.
    use_counts: dict[str, int] = {}

    def count_operand(op) -> None:
        if isinstance(op, Name):
            use_counts[op.name] = use_counts.get(op.name, 0) + 1
        elif isinstance(op, FieldRef) and op.index is not None:
            count_operand(op.index)
        elif isinstance(op, SpanLit):
            for item in op.items:
                count_operand(item)

    def count_stmts(stmts) -> None:
        for s in stmts:
            if isinstance(s, Let):
                for a in s.value.args:
                    count_operand(a)
            elif isinstance(s, Guard):
                count_operand(s.cond)
            elif isinstance(s, Publish):
                for b in s.bindings:
                    count_operand(b.value)
                for d in s.debts:
                    if d.kind is DebtKind.owned:
                        use_counts[d.subject] = use_counts.get(d.subject, 0) + 1
            elif isinstance(s, Each):
                count_operand(s.lo)
                count_operand(s.hi)
                count_stmts(s.body)

    for b in blocks.values():
        count_stmts(b.stmts)
        t = b.term
        if isinstance(t, Branch):
            count_operand(t.cond)
        elif isinstance(t, CallTerm):
            for a in t.args:
                count_operand(a)
        elif isinstance(t, Match):
            count_operand(t.subject)
        elif isinstance(t, Exit):
            for a in t.args:
                count_operand(a)
        elif isinstance(t, Goto):
            for a in t.target.args:
                count_operand(a)
        for e in term_edges(t):
            if e.target is not None:
                for a in e.target.args:
                    count_operand(a)

    # Match `%t = own.Take x` to its unique `own.Close %t` before `pub_idx`.
    candidates: dict[str, tuple[int, str]] = {}
    for i in range(pub_idx):
        st = block.stmts[i]
        if (isinstance(st, Let) and isinstance(st.value, Call)
                and st.value.callee == "own.Take"
                and len(st.value.args) == 1
                and isinstance(st.value.args[0], Name)):
            x = st.value.args[0].name
            if x in spent_set and use_counts.get(st.name, 0) == 1:
                candidates[st.name] = (i, x)

    close_idx_of: dict[str, int] = {}
    for j in range(pub_idx):
        st = block.stmts[j]
        if (isinstance(st, Let) and isinstance(st.value, Call)
                and st.value.callee == "own.Close"
                and len(st.value.args) == 1
                and isinstance(st.value.args[0], Name)
                and st.value.args[0].name in candidates):
            tname = st.value.args[0].name
            take_i, _ = candidates[tname]
            if take_i < j:
                close_idx_of[tname] = j

    pairs: dict[str, str] = {}
    for tname, j in close_idx_of.items():
        take_i, x = candidates[tname]
        ok = True
        for mid in range(take_i + 1, j):
            mst = block.stmts[mid]
            if not (isinstance(mst, Let) and isinstance(mst.value, Call)
                    and mst.value.callee in ("own.Take", "own.Close")):
                ok = False
                break
        if ok:
            pairs[tname] = x
    return pairs


def acquired_on_entry(program: Program, blocks) -> dict[str, frozenset[str]]:
    """The operands whose owner an acquire() took before each block, on
    every path into it; paths that disagree cannot be lowered"""
    taken = {
        label: frozenset(
            s.value.args[0].name for s in block.stmts
            if isinstance(s, Let) and s.value.callee in ("own.Take", "own.Evict"))
        for label, block in blocks.items()}
    entry = next(iter(blocks))
    result: dict[str, frozenset[str]] = {entry: frozenset()}
    work = [entry]
    while work:
        label = work.pop()
        out = result[label] | taken[label]
        for key in successors(blocks[label].term):
            known = result.get(key)
            if known is None:
                result[key] = out
                work.append(key)
            elif known != out:
                raise Unsupported(f"own.Take on some paths into {key} only")
    return {label: result.get(label, frozenset()) for label in blocks}


def calls_extern(program: Program, callee: str) -> bool:
    """Whether an operation calls an extern (a C call, or an inline row
    that may make one); language forms and pure expressions do not"""
    x = program.externs.get(callee)
    return x is not None and makes_call(x)


def block_calls(program: Program, block: Block) -> bool:
    """Whether a block may make a call before its terminator leaves it: an
    extern row, or a publication, whose retirements may deallocate"""
    for st in block.stmts:
        if isinstance(st, Publish):
            return True
        if isinstance(st, Let) and calls_extern(program, st.value.callee):
            return True
    t = block.term
    if isinstance(t, CallTerm):
        x = program.externs.get(t.callee)
        return x is None or makes_call(x)
    return False


def is_cold_edge(e: Edge) -> bool:
    return e.target is None or e.freq is Freq.cold


def cold_blocks(flat: FlatGraph, skip: set[str]) -> set[str]:
    """The blocks that run out of line, from the declared frequencies: a
    block is cold when every way into it is a cold edge, a goto that
    replaced a macro's exit through a cold edge, or comes from a cold block.
    The entry and the blocks in skip are never cold."""
    into: dict[str, list[tuple[str, bool]]] = {label: [] for label in flat.blocks}
    for label, b in flat.blocks.items():
        t = b.term
        if isinstance(t, (Branch, CallTerm)):
            for e in term_edges(t):
                if e.target is not None:
                    into[e.target.label].append((label, is_cold_edge(e)))
        else:
            for nxt in successors(t):
                into[nxt].append((label, label in flat.cold_gotos))
    # Start from every block and drop those with a hot way in
    cold = {label for label, ways in into.items()
            if ways and label != "entry" and label not in skip}
    changed = True
    while changed:
        changed = False
        for label in list(cold):
            if not all(c or p in cold for p, c in into[label]):
                cold.discard(label)
                changed = True
    return cold


def cold_exit_blocks(flat: FlatGraph) -> set[str]:
    """The blocks from which every path ends in a cold exit"""
    out: set[str] = set()
    changed = True
    while changed:
        changed = False
        for label, b in flat.blocks.items():
            if label in out:
                continue
            t = b.term
            if isinstance(t, Exit):
                cold = t.kind in COLD_EXITS
            elif isinstance(t, (Goto, Branch, CallTerm)):
                succ = successors(t)
                cold = bool(succ) and all(s_ in out for s_ in succ)
            else:
                cold = False
            if cold:
                out.add(label)
                changed = True
    return out


def cold_heads(program: Program, flat: FlatGraph, cold: set[str]) -> set[str]:
    """The cold blocks entered from a block that is not cold, whose region
    (every block they reach) makes a call: such a region is outlined
    (ArmLowerer.outline_cold), and a region without one costs the arm no
    more than its own cold branch would."""
    heads = set()
    for label in cold:
        preds = [p for p, b in flat.blocks.items() if label in successors(b.term)]
        if all(p in cold for p in preds):
            continue
        region, todo = set(), [label]
        while todo:
            lb = todo.pop()
            if lb not in region:
                region.add(lb)
                todo.extend(successors(flat.blocks[lb].term))
        if any(block_calls(program, flat.blocks[lb]) for lb in region):
            heads.add(label)
    return heads


REJOIN_DISPATCH = re.compile(
    r"(?<![A-Za-z0-9_])(DISPATCH\(\);|IR_BRANCH\(|ROP_JIT_WARM\()"
)

# Outlined functions (IR_OUTLINED_FN) do not emit INSTRUCTION_STATS and therefore
# have no local `bool ir_leaf_drained` variable.  Forbid any exit macro that
# depends on `ir_leaf_drained` or bypasses IR_SWITCH_TO_OBSERVING_AT().
FORBIDDEN_OUTLINE_EXITS = re.compile(
    r"(?<![A-Za-z0-9_])("
    r"DISPATCH\(\)"
    r"|DISPATCH_NO_REJOIN\(\)"
    r"|IR_BRANCH\("
    r"|ROP_JIT_WARM\("
    r"|IR_JIT_WARM_AT\("
    r"|IR_JIT_EVENT(?:_AT)?\("
    r")"
)

# Non-generic arms that may run in the interpreter while their code has a live
# method-JIT unit (unlowered arms, or span-capped arms such as Build.* with
# count > 16).  Their interpreter handlers rejoin the unit at the next word
# without adding any rejoin check to hot specialized interpreter arms.
REJOIN_NON_GENERIC_ARMS = frozenset({
    "Build.Tuple",
    "Build.List",
    "Build.Set",
    "Build.Map",
    "Function.Make",
    "BuildSlice.Generic",
    "BuildText.Join",
    "SuperAttr.Builtin",
    "SuperMethod.Builtin",
    "GetAttr.PointerSlot",
    "GetMethod.LazyDict",
    "Rotate.Cycle",
    "Unpack.Tuple",
    "Unpack.List",
    "UnpackStar.Iterable",
    "ExceptMatch.Match",
    "ExceptGroupMatch.Split",
    "CleanupThrow.Generic",
    "EndAsyncFor.Generic",
})


def rejoin(line: str) -> str:
    """An outlined region that goes on at the word's next word
    or its target goes on in the frame's unit when its code has one
    (IR_OUTLINE_DISPATCH, Python/ceval_macros.h): one copy of the region
    serves the evaluator's arm and every compiled copy, and a frame that a
    compiled copy sent here goes back to compiled code at once."""
    def _replace(m: re.Match[str]) -> str:
        tok = m.group(1)
        if tok == "DISPATCH();":
            return "IR_OUTLINE_DISPATCH();"
        if tok == "ROP_JIT_WARM(":
            return "ROP_OUTLINE_JIT_WARM("
        return "IR_OUTLINE_BRANCH("
    return REJOIN_DISPATCH.sub(_replace, line)


def verify_outlined_region_exits(name: str, body: Sequence[str]) -> None:
    """Fail code generation if an IR_OUTLINED_FN body emits an exit macro
    that relies on per-handler `ir_leaf_drained` instead of an outline-safe
    observer-switching exit."""
    for line in body:
        m = FORBIDDEN_OUTLINE_EXITS.search(line)
        if m is not None:
            raise AssertionError(
                f"IR_OUTLINED_FN({name}) contains forbidden exit {m.group(1)!r} "
                f"in line {line!r}; use IR_OUTLINE_DISPATCH / IR_OUTLINE_BRANCH "
                f"/ ROP_OUTLINE_JIT_WARM so observer switches are never elided"
            )


def is_transfer(program: Program, callee: str) -> bool:
    x = program.externs.get(callee)
    return (x is not None and x.c is not None
            and CONVENTIONS[x.c.convention].transfer)


def pending_blockers(program: Program, arm: Arm) -> list[str]:
    """Every row without a C body and every macro without a graph that the
    arm reaches, directly or through the macros it calls, in name order"""
    found: set[str] = set()
    seen: set[str] = set()

    def walk(graph) -> None:
        for b in graph.blocks:
            for s in flat_stmts(b.stmts):
                if isinstance(s, Let):
                    visit(s.value.callee)
            if isinstance(b.term, CallTerm):
                visit(b.term.callee)

    def visit(name: str) -> None:
        if name in seen:
            return
        seen.add(name)
        x = program.externs.get(name)
        if x is not None and x.c is None:
            found.add(name)
        m = program.macros.get(name)
        if m is not None:
            if m.graph is None:
                found.add(name)
            else:
                walk(m.graph)

    walk(arm.graph)
    return sorted(found)


@dataclass
class Lowering:
    """The statements of one arm, with its decoding and labels"""
    arm: str
    words: int = 0           # operand words after the head, which dispatch skips
    # The C expression of the payload words that follow them (an argument
    # descriptor's homes, four to a word), if the family has a payload
    payload: str | None = None
    # A span instruction's word count, from its counts and the constant
    # geometry of its layout (span_words())
    spans: str | None = None
    decls: list[str] = field(default_factory=list)
    body: list[str] = field(default_factory=list)
    # The arm's cold regions, each a function of its own (outline_cold)
    cold: list["ColdRegion"] = field(default_factory=list)
    # Rule HT-R1: the arm publishes its pc on entry, not at its escape
    # points (ArmLowerer.resolve_publish)
    publish_entry: bool = True


@dataclass
class ColdRegion:
    """A region of an arm, outlined: the function NAME runs it from its
    head, given the values that the arm computed before the head and the
    region reads, which travel in the activation (IR_OUTLINE_IN).  A cold
    region (J5) is rare; a declared one (`outline`) is hot."""
    name: str                               # the function, Cold_ or Out_<arm>_<head>
    head: str                               # the head's C label
    live: list[tuple[str, str]]             # (C type, local) of each value
    body: list[str]
    hot: bool = False


def switch_chains(program: Program, blocks: Mapping[str, Block], order: Iterable[str],
                  types: Mapping[str, Type], trails: Container[str]) -> dict[str, Block]:
    """The blocks with each chain of two or more tests of one value against
    enum members (a cf.Match, rop_check.desugar_matches) made one
    rop_model.Match terminator, whose lowering is a C switch.  A test is a
    block's last statement, `%t = arith.Eq %v, E.M`, and its terminator a
    cf.Branch on %t; the chain goes on along the false edge to a block that
    holds only the next test and that nothing else reaches.  The compiler
    sees a switch where a chain of ifs, threaded into the tests around it,
    stays a chain of compares.  A test that writes a case trail
    (rop_record) stays a branch."""
    preds: dict[str, int] = {}
    for b in blocks.values():
        for label in successors(b.term):
            preds[label] = preds.get(label, 0) + 1

    def test_of(b: Block) -> tuple[Operand, str] | None:
        t = b.term
        last = b.stmts[-1] if b.stmts else None
        if not (isinstance(t, Branch) and isinstance(t.cond, Name) and b.label not in trails
                and isinstance(last, Let) and last.name == t.cond.name
                and last.value.callee == "arith.Eq"):
            return None
        subject, member = last.value.args
        m = member_constant(program, types, member)
        if m is None or member_constant(program, types, subject) is not None:
            return None
        return subject, member.name

    out = dict(blocks)
    inner: set[str] = set()
    for label in order:
        b = blocks[label]
        head = test_of(b)
        if head is None or label in inner:
            continue
        subject, _ = head
        cases: list[Edge] = []
        seen: set[str] = set()
        chain: list[str] = []
        cur = b
        while True:
            test = test_of(cur)
            assert test is not None
            member = test[1]
            if member.rpartition(".")[2] in seen:
                break
            seen.add(member.rpartition(".")[2])
            cases.append(replace(cur.term.if_true, case=member))
            no = cur.term.if_false
            nxt = blocks.get(no.target.label) if no.target is not None else None
            if (nxt is None or no.target.args or nxt.params or len(nxt.stmts) != 1
                    or preds.get(no.target.label) != 1 or test_of(nxt) is None
                    or test_of(nxt)[0] != subject
                    or test_of(nxt)[1].rpartition(".")[2] in seen):
                cases.append(replace(no, case=MATCH_OTHER))
                break
            chain.append(no.target.label)
            cur = nxt
        if len(chain) == 0:
            continue
        inner.update(chain)
        for c in chain:
            del out[c]
        out[label] = replace(b, stmts=b.stmts[:-1], term=Match(subject, tuple(cases), b.term.span))
    return out


class ArmLowerer:
    def __init__(self, program: Program, arm: Arm | Macro, numbers: Mapping[str, int],
                 points: Mapping[str, int], generic: Mapping[str, str | None],
                 outline_cold: bool = True, build: Build = Build.gil) -> None:
        self.program = program
        # An arm of the evaluator outlines its cold regions; a completion,
        # which returns to its caller, keeps them
        self.outline_cold_regions = outline_cold
        self.arm = arm
        self.info: FlatGraph = flatten(program, arm, build)
        self.family: Family | None = None
        self.enc: Encoding | None = None
        self.placements: dict[str, Placement] = {}
        # A home group's projections: g.p is the home at g's field plus i
        self.parts: dict[str, tuple[str, int]] = {}
        # The projections whose declared type admits a tagged index
        self.index_parts: set[str] = set()
        # A slot-class member arm (`over(locals: ...)`): each locals
        # operand's class, a constant, True for a local
        self.fixed_local: dict[str, bool] = {}
        # The elements of the arm's refined lists (`args: [obj: Src]`)
        self.elements: dict[str, ElementRef] = {}
        if isinstance(arm, Arm):
            self.elements = arm_elements(arm)
            self.family = program.families[arm.family]
            self.enc = program.encodings[arm.family]
            self.placements = {p.operand: p for p in self.enc.placements}
            self.parts = {f"{p.name}.{q}": (p.name, i) for p in self.family.params
                          for i, q in enumerate(group_parts(p.type))}
            self.index_parts = {f"{p.name}.{q.name}" for p in self.family.params
                                for q in group_part_decls(p.type) if q.index}
            self.fixed_local = fixed_locals(program, arm)
        self.points = points
        self.generic = generic
        self.prefix = "rop_" + arm.name.replace(".", "_")
        self.blocks = dict(self.info.blocks)
        self.lines: list[str] = []
        self.decls: list[str] = []
        self.decl_list: list[Decl] = []
        self.declared: set[str] = set()
        self.homes: dict[str, str] = {}      # operand -> its home pointer
        self.temp = 0
        self.targeted: set[str] = set()      # blocks reached by a goto
        self.next_label: str | None = None
        self.acquired: set[str] = set()      # operands whose owner acquire() took
        # value spans: the span operand each name stands for, until the extern call
        # that takes it gathers the values (_PyRopSpan_<extern>)
        self.value_spans: dict[str, tuple[str, str]] = {}
        self.span_call = False
        self.acquired_in: dict[str, frozenset[str]] = {}  # ... on every path into a block
        # The point being lowered and the facts the verifier proved there
        self.at: rop_facts.Point = ("", ())
        self.current_facts = rop_facts.NO_FACTS
        # The closes emitted last, which a dispatching exit takes as its
        # tail closes (lower_tail_closes); any other line emits them first
        self.pending_closes: list[str] = []
        self.tails = 0
        self.cold: list[ColdRegion] = []
        # Rule HT-R1: the block being lowered, the blocks with an escape
        # point, and whether the arm publishes its pc on entry instead
        self.cur_label: str | None = None
        self.escaped: set[str] = set()
        self.sets_pc: set[str] = set()
        self.publish_entry = True
        # The edges of extern calls that write the word's case trail
        # (rop_record): (block, case) -> the trail number
        self.trails: dict[tuple[str, str], int] = (
            rop_record.trail_edges(program, self.blocks, self.info.order,
                                   self.info.origin)
            if isinstance(arm, Arm) and arm.completion is None and not arm.observes
            else {})

    # Names

    def local(self, name: str) -> str:
        if name in RESERVED:
            raise Unsupported(f"{self.arm.name}: the name {name} is reserved by the handler")
        return name

    def declare(self, name: str, ctype: str, init: str | None = None) -> None:
        if name in self.declared:
            return
        self.declared.add(name)
        self.decl_list.append(Decl(name, ctype))
        self.decls.append(f"{ctype} {name}" + (f" = {init}" if init else "") + ";")

    def new_temp(self, ctype: str, stem: str = "t") -> str:
        self.temp += 1
        name = f"{stem}{self.temp}"
        self.declare(name, ctype)
        return name

    def escape(self, sets_pc: bool = False) -> None:
        """Rule HT-R1: an escape point follows, one that may set the pc if
        sets_pc.  The first of a block is preceded by a publication of the
        pc, which resolve_publish keeps where some path into the block
        passed no escape point."""
        if self.cur_label is None:
            return
        if sets_pc:
            self.sets_pc.add(self.cur_label)
        if self.cur_label in self.escaped:
            return
        self.escaped.add(self.cur_label)
        self.lines.append(PUBLISH_MARK + self.cur_label)

    def flush_closes(self) -> None:
        """Emit the pending closes as inline closes"""
        if self.pending_closes:
            # A close may deallocate, and a finalizer may read the pc
            self.escape()
        self.lines += [f"_PyValue_XCloseDraining({v});" for v in self.pending_closes]
        self.pending_closes = []

    def emit(self, line: str) -> None:
        self.flush_closes()
        self.lines.append(line)

    def close(self, value: str) -> None:
        """Close an owned value: at once, or as a tail close if a
        dispatching exit follows"""
        self.pending_closes.append(value)

    # Operands

    def slot(self, operand: str) -> Slot:
        p = self.placements[operand]
        if p.kind not in (FieldKind.home, FieldKind.feedback, FieldKind.name,
                          FieldKind.imm, FieldKind.target, FieldKind.vector) or not p.slots:
            raise Unsupported(f"{self.arm.name}: operand {operand} is a {p.kind.name} field")
        slot = p.slots[0]
        if len(p.slots) > 1 and p.kind is not FieldKind.target:
            raise Unsupported(f"{self.arm.name}: operand {operand} takes {len(p.slots)} fields")
        if slot.word != 0 and p.kind is not FieldKind.feedback:
            raise Unsupported(f"{self.arm.name}: operand {operand} is in an operand word")
        return slot

    def field(self, operand: str) -> str:
        """The C expression of an operand's field.  The head's fields are
        IR_A to IR_D; a field of an operand word is read from the word at its
        place after the head, which the handler has not yet passed over."""
        slot = self.slot(operand)
        if slot.word == 0:
            return f"IR_{slot.name}(ir_word)"
        return (f"((uint32_t)(this_instr[{slot.word}] >> {slot.offset - 64 * slot.word})"
                f" & {(1 << slot.width) - 1:#x})")

    def is_home(self, name: str) -> bool:
        """An operand field, a projection of a home group or an element of a
        refined list"""
        return name in self.placements or name in self.parts or name in self.elements

    def list_count(self, operand: str) -> str:
        """The C expression of a list operand's length: a span's count field,
        or the operands of an Args after its self slot"""
        if self.is_span_operand(operand):
            return self.field(operand)
        return "(_PyIR_CallSlotOperands(ir_word) - _PyIR_CallHasSelf(ir_word))"

    def element_index(self, name: str) -> str:
        """The frame index of an element's home: an Args's operand after the
        self slot, or a span's element among the word's spans"""
        e = self.elements[name]
        if not self.is_span_operand(e.operand):
            return f"_PyIR_CallOperand(this_instr, _PyIR_CallHasSelf(ir_word) + {e.index})"
        before = []
        for n in self.placements:
            if n == e.operand:
                break
            if self.is_span_operand(n):
                before.append(self.field(n))
        first = " + ".join(before + [str(e.index)])
        return (f"_PyIR_SpanElementAt(this_instr, {len(self.enc.elements)}, "
                f"{self.enc.words}, {first})")

    def entry_asserts(self) -> list[str]:
        """The assert() of each list length and declared type of the arm's
        signature: what the admission and the translator guarantee, checked
        at the arm's entry in a build with assertions"""
        assert isinstance(self.arm, Arm)
        out = [f"assert({self.list_count(n)} == {k});"
               for n, k in refined_lists(self.arm).items()]
        for name, t in operand_tests(self.arm):
            if t.kind is TestKind.members:
                v = self.expr_text(Name(name))
                out.append("assert(" + " || ".join(
                    f"{v} == {enum_c_name(t.enum, m)}" for m in t.members) + ");")
                continue
            index = self.element_index(name) if name in self.elements else self.home_index(name)
            v = f"PyValue_Borrow(IR_SLOT({index}))"
            if t.kind is TestKind.index:
                out.append(f"assert(PyValue_IsTaggedIndex({v}));")
            elif t.kind is TestKind.exception:
                out.append(f"assert(PyValue_IsObject({v}) && "
                           f"PyExceptionInstance_Check(PyValue_AsKnownObjectBorrow({v})));")
            else:
                assert t.builtin is not None
                out.append(f"assert(PyValue_IsObject({v}) && "
                           f"Py_IS_TYPE(PyValue_AsKnownObjectBorrow({v}), &{t.builtin.value}));")
        return out

    def home_index(self, operand: str) -> str:
        """The frame index of an operand's home"""
        if operand in self.elements:
            return self.element_index(operand)
        if operand in self.parts:
            group, i = self.parts[operand]
            return f"({self.field(group)} + {i})" if i else self.field(group)
        return self.field(operand)

    def home(self, operand: str) -> str:
        """The address of an operand's home, declared on first use"""
        if operand not in self.homes:
            name = "home_" + cname(operand)
            self.homes[operand] = name
            self.declare(name, "PyValue *const", f"&IR_SLOT({self.home_index(operand)})")
        return self.homes[operand]

    def home_field(self, operand: str) -> tuple[str, int] | None:
        """The head's field that names an operand's home, and the home's
        place after the slot it names; None for an operand word's field and
        an element"""
        if operand in self.elements:
            return None
        group, i = self.parts.get(operand, (operand, 0))
        slot = self.slot(group)
        return (slot.name, i) if slot.word == 0 else None

    def home_load(self, operand: str) -> str:
        """The value in an operand's home.  The bindings address a home
        that a head's field names by the field (IR_HOME_LOAD,
        Python/ceval_macros.h): a stencil folds it into the mov."""
        home, f = self.home(operand), self.home_field(operand)
        return f"IR_HOME_LOAD({home}, {f[0]}, {f[1]})" if f else f"(*{home})"

    def home_write(self, operand: str, value: str) -> str:
        """The statement that writes value to an operand's home"""
        home, f = self.home(operand), self.home_field(operand)
        if f:
            return f"IR_HOME_WRITE({home}, {f[0]}, {f[1]}, {value});"
        return f"_PyFrame_WriteHome(frame, {home}, {value});"

    def home_take(self, operand: str) -> str:
        """The value in an operand's home, which is cleared"""
        home, f = self.home(operand), self.home_field(operand)
        if f:
            return f"IR_HOME_TAKE({home}, {f[0]}, {f[1]})"
        return f"_PyFrame_TakeHome(frame, {home})"

    def is_vector(self, operand: str) -> bool:
        """An argument descriptor (Args): its homes follow in the payload
        words.  Other vector operands are spans (is_span_operand)."""
        p = self.placements.get(operand)
        return (p is not None and p.kind is FieldKind.vector
                and not self.is_span_operand(operand))

    def local_flag(self, operand: str) -> str | None:
        """The word's flag that marks the home a local's; None for a
        projection, which is always a temporary, and for an operand whose
        class the member arm fixes (is_local)"""
        if operand in self.parts or operand in self.fixed_local:
            return None
        return f"IR_F_LOCAL_{self.slot(operand).name}"

    def is_local(self, operand: str) -> bool | None:
        """Whether the operand's home is a local: a constant for a
        projection (never) and for an operand the member arm fixes, None
        where the word's flag says"""
        if operand in self.parts:
            return False
        return self.fixed_local.get(operand)

    def is_vacant(self, operand: str) -> bool:
        """Whether the member arm fixes the operand's home as a temporary:
        a destination temporary is vacant by construction
        (rop_check.check_contract), so it has no old value to close.  A
        projection is a temporary too, but not a vacant one.  An arm with a
        call argument vector (Args) retires temporary arguments after writing
        dst (_PyRop_SpendArgs skips home_dst), so a destination temporary may
        still hold a spent argument and must save and close it."""
        if self.fixed_local.get(operand) is not False:
            return False
        return not any(self.is_vector(name) for name in self.placements)

    def flag_test(self, operand: str) -> str:
        """The C condition that the operand's home is a local"""
        fixed = self.is_local(operand)
        if fixed is not None:
            return "1" if fixed else "0"
        return f"(ir_word & {self.local_flag(operand)})"

    # Expressions

    def type_of(self, e: Operand) -> Type:
        if isinstance(e, Name):
            # An enum member has no entry: it is the C constant of its name
            return self.info.types.get(e.name)
        if isinstance(e, Nat):
            return ScalarType(Scalar.U64)
        if isinstance(e, BoolLit):
            return ScalarType(Scalar.Bool)
        if isinstance(e, Call):
            if e.callee == "frame.Use":
                return HandleType(Handle.B)
            if e.callee in ("own.Dup", "own.Take", "own.Evict"):
                return HandleType(Handle.O)
            if e.callee in ("own.Close", UNLOCK):
                return ScalarType(Scalar.Unit)
            if e.callee == LOCK:
                return ScalarType(Scalar.Bool)
            if e.callee == "fb.Candidate":
                return None
            if e.callee == "val.Count":
                return ScalarType(Scalar.Size)
            if e.callee in ("frame.Slot", "frame.DiscardSlot"):
                return ScalarType(Scalar.U16)
            if e.callee == "val.Unwrap":
                have = self.type_of(e.args[0])
                assert isinstance(have, WrapType)
                return have.arg
            if e.callee == FRAME_ALLOCATE:
                return HandleType(Handle.NewFrame)
            if e.callee == FRAME_DEPARTED:
                return HandleType(Handle.DeadFrame)
            if e.callee in rop_layouts.FIELD_OPS:
                return self.field_op_type(e)
            x = self.program.externs.get(e.callee)
            if x is not None and not isinstance(x.result, Cases):
                return x.result.type
        raise Unsupported(f"{self.arm.name}: the type of {e}")

    def srcs(self, e: SpanLit) -> str:
        """The homes and local flags of a span of source operands"""
        names = []
        for item in e.items:
            if not isinstance(item, Name) or not self.is_home(item.name):
                raise Unsupported(f"{self.arm.name}: a span item {item} is not an operand")
            names.append(item.name)
        homes = ", ".join(self.home(n) for n in names)
        # Built where a row needs it, which is a cold exit: a named local
        # rather than an address-taken compound literal
        srcs = self.new_temp("_PyRopSrcs", "srcs")
        self.emit(f"{srcs} = (_PyRopSrcs){{frame, {len(names)}, "
                  f"{{{self.local_flags(names)}}}, {{{homes}}}}};")
        return f"&{srcs}"

    def local_flags(self, names: list[str]) -> str:
        return ", ".join(t if (t := self.flag_test(n)) in ("0", "1") else f"!!{t}"
                         for n in names)

    def is_span_operand(self, operand: str) -> bool:
        """A vector operand other than an argument descriptor (Args), whose
        homes follow in the payload words"""
        p = self.placements.get(operand)
        return (p is not None and p.kind is FieldKind.vector
                and not is_args(next(x for x in self.family.params
                                     if x.name == operand).type))

    def is_span(self, e: Operand) -> bool:
        return isinstance(e, Name) and self.is_span_operand(e.name)

    def span(self, operand: str) -> str:
        """A span operand: its count, the index of its first element among
        the elements of the word's spans, which follow in declaration order,
        and the layout's constant geometry: the elements in the head's
        trailing fields and the fixed operand words before the rest
        (pycore_ir.h, _PyIR_SpanElementAt())"""
        before = []
        for name, p in self.placements.items():
            if name == operand:
                break
            if self.is_span_operand(name):
                before.append(self.field(name))
        first = " + ".join(before) or "0"
        span = self.new_temp("_PyRopSpan", "span")
        self.emit(f"{span} = (_PyRopSpan){{frame, this_instr, {first}, "
                  f"{self.field(operand)}, {len(self.enc.elements)}, {self.enc.words}}};")
        return f"&{span}"

    def row_symbol(self, x: Extern) -> str:
        assert x.c is not None
        if self.span_call:
            # The out-of-line wrapper that gathers the span's values and calls the
            # extern (span_wrapper, rop_generator.write_spans)
            self.span_call = False
            return span_wrapper(x)
        return x.c.symbol

    def c_args(self, args, params) -> list[str]:
        """The C arguments of a row call: a token has no value, a span of
        sources is passed by address"""
        out = []
        for a, p in zip(args, params):
            t = p.type
            if isinstance(t, HandleType) and t.handle in TOKENS:
                continue
            if isinstance(t, SchemaType) and t.ctor is SchemaCtor.Ticket:
                continue
            if isinstance(a, Name) and a.name in self.value_spans:
                out.append(self.span(self.value_spans[a.name][1]))
                self.span_call = True
            elif isinstance(a, SpanLit):
                out.append(self.srcs(a))
            elif self.is_span(a):
                out.append(self.span(a.name))
            elif (t in (HandleType(Handle.Src), HandleType(Handle.Local),
                        HandleType(Handle.Cell),
                        WrapType(Wrap.Maybe, HandleType(Handle.Src)))
                    and isinstance(a, Name) and self.is_home(a.name)):
                # A row that reads or spends a home takes its address
                out.append(self.home(a.name))
            elif (isinstance(t, SchemaType) and t.ctor is SchemaCtor.Fb
                  and isinstance(t.schema, SchemaVar)):
                # A row over every schema reads the entry's common header
                out.append(f"&{self.expr_text(a)}->h")
            else:
                out.append(self.expr(a, t))
        return out

    def expr(self, e: Operand, want: Type | None = None) -> str:
        if isinstance(e, Call) and e.callee in rop_layouts.ARITH:
            return self.arith_expr(e, want)
        if isinstance(e, Call) and e.callee == rop_layouts.CAST:
            ctype = c_type(want, self.program.layouts) if want is not None else None
            val = self.expr_text(e.args[0])
            return f"(({ctype})({val}))" if ctype is not None else val
        if isinstance(e, Call) and e.callee in rop_layouts.MEM_LOADS:
            return self.mem_load_expr(e, want)
        if (isinstance(e, Call) and e.callee in ("own.Take", "own.Evict") and len(e.args) == 1
                and want == WrapType(Wrap.Maybe, HandleType(Handle.O))):
            return self.maybe_take(e.args[0], e.callee == "own.Evict")
        text = self.expr_text(e)
        if want is None:
            return text
        have = self.type_of(e)
        if have == HandleType(Handle.O) and want == HandleType(Handle.B):
            return f"PyValue_Borrow({text})"
        return text

    def arith_expr(self, e: Call, want: Type | None) -> str:
        """An integer operation in the C type of its result; a signed
        wrapping one and a left shift through uint64_t, as the backend
        computes them (rop_layouts.WRAPPING): C leaves signed overflow
        undefined"""
        ctype = c_type(want, self.program.layouts) if want is not None else None
        a, b = (self.expr_text(x) for x in e.args)
        op = rop_layouts.ARITH[e.callee]
        if ctype is None:
            return f"(({a}) {op} ({b}))"
        if e.callee == "arith.ShrU":
            return f"(({ctype})((uint64_t)({a}) >> (uint64_t)({b})))"
        if ((e.callee in rop_layouts.WRAPPING or e.callee == "arith.Shl")
                and not ctype.startswith(("uint", "size_t"))):
            return f"(({ctype})((uint64_t)({a}) {op} (uint64_t)({b})))"
        return f"(({ctype})({a}) {op} ({ctype})({b}))"

    def mem_load_expr(self, e: Call, want: Type | None) -> str:
        base, off = self.expr_text(e.args[0]), self.expr_text(e.args[1])
        width, utype, _ = rop_layouts.MEM_LOADS[e.callee]
        addr = f"((const char *)({base}) + (ptrdiff_t)({off}))"
        if width == 8:
            if want in (HandleType(Handle.B), WrapType(Wrap.Maybe, HandleType(Handle.B))):
                return f"PyValue_Borrow(*(const PyValue *){addr})"
            if isinstance(want, LayoutType) or want == HandleType(Handle.Obj):
                ctype = c_type(want, self.program.layouts)
                return f"(*({ctype} const *){addr})"
        raw = f"(*(const {utype} *){addr})"
        if want is not None:
            ctype = c_type(want, self.program.layouts)
            return f"(({ctype}){raw})"
        return raw

    def lower_mem_stmt(self, s: Let) -> None:
        e = s.value
        base, off = self.expr_text(e.args[0]), self.expr_text(e.args[1])
        if e.callee == rop_layouts.MEM_PREFETCH:
            self.emit(f"(void)((const char *)({base}) + (ptrdiff_t)({off}));")
            return
        width, utype, _ = rop_layouts.MEM_STORES[e.callee]
        addr = f"((char *)({base}) + (ptrdiff_t)({off}))"
        val = self.expr_text(e.args[2])
        vt = self.type_of(e.args[2])
        if width == 8 and vt in (HandleType(Handle.B), WrapType(Wrap.Maybe, HandleType(Handle.B))):
            self.emit(f"*(PyValue *){addr} = _PyValue_FromBorrow({val});")
        elif width == 8 and (isinstance(vt, LayoutType) or vt == HandleType(Handle.Obj)):
            self.emit(f"*(void **){addr} = (void *)({val});")
        else:
            self.emit(f"*({utype} *){addr} = ({utype})({val});")

    def expr_text(self, e: Operand) -> str:
        if isinstance(e, Name):
            if e.name in self.parts:
                return self.home(e.name)
            if e.name in self.placements:
                return self.operand_value(e.name)
            if e.name in ENVIRONMENT_C:
                return ENVIRONMENT_C[e.name]
            if e.name not in self.info.types:
                member = enum_of_member(self.program.enums, e.name)
                if member is not None:
                    return enum_c_name(*member)
                return e.name.rsplit(".", 1)[-1]
            return self.local(e.name)
        if isinstance(e, Nat):
            return str(e.value)
        if isinstance(e, BoolLit):
            return "true" if e.value else "false"
        if isinstance(e, Call):
            return self.call_expr(e)
        raise Unsupported(f"{self.arm.name}: expression {e}")

    def immediate(self, operand: str) -> str:
        """An immediate operand's value: its head fields, low field first"""
        p = self.placements[operand]
        if p.kind is FieldKind.flag:
            return f"(((uint32_t)(ir_word) >> {p.shift}) & 1u)"
        if not p.slots or any(s.word != 0 for s in p.slots):
            raise Unsupported(f"{self.arm.name}: immediate {operand} is not in the head")
        if p.shared:
            field = f"((uint32_t)IR_{p.slots[0].name}(ir_word) >> {p.shift})"
            return f"({field} & {(1 << p.bits) - 1:#x})"
        parts = [f"((uint32_t)IR_{s.name}(ir_word) << {12 * i})" if i else
                 f"(uint32_t)IR_{s.name}(ir_word)" for i, s in enumerate(p.slots)]
        return "(" + " | ".join(parts) + ")" if len(parts) > 1 else parts[0]

    def operand_value(self, operand: str) -> str:
        """A name, feedback, home or immediate operand read as a value: the
        interned name, the site's entry (the entry is declared by its own
        field), the address of the home, which a row reads or writes
        itself, or the immediate"""
        p = self.placements[operand]
        if p.kind is FieldKind.home:
            return self.home(operand)
        if p.kind in (FieldKind.imm, FieldKind.flag):
            return self.immediate(operand)
        if p.kind is FieldKind.name:
            return f"_PyRop_NameAt(frame, {self.field(operand)})"
        if p.kind is FieldKind.feedback:
            param = next(x for x in self.family.params if x.name == operand)
            struct = entry_struct(self.program.layouts, param.type.schema)
            if struct is None:
                raise Unsupported(f"{self.arm.name}: no C entry type for feedback "
                                  f"{param.type.schema}")
            return f"(({struct} *)IR_FB({self.field(operand)}))"
        if p.kind is FieldKind.imm:
            param = next(x for x in self.family.params if x.name == operand)
            if param.type == ScalarType(Scalar.Bool):
                return f"({self.field(operand)} != 0)"
            return self.field(operand)
        if p.kind is FieldKind.target:
            return self.target_value(operand)
        if p.kind is FieldKind.vector and p.slots:
            return "this_instr"
        raise Unsupported(f"{self.arm.name}: operand {operand} used as a value")

    def target_value(self, operand: str) -> str:
        """A branch or jump target: the word the signed distance in the
        operand's field or fields leads to, counted from the word after the
        head, whether or not the family has operand words"""
        p = self.placements[operand]
        first = p.slots[0]
        assert [s.offset for s in p.slots] == [first.offset + 12 * i for i in range(len(p.slots))]
        # Shift the field's top bit to the word's, then shift arithmetically
        # down: two instructions decode and sign-extend it
        top = first.offset + p.bits
        assert top <= 64
        field = (f"Py_ARITHMETIC_RIGHT_SHIFT(int64_t, (int64_t)(ir_word << {64 - top}), "
                 f"{64 - p.bits})")
        return f"(this_instr + 1 + {field})"

    def field_lvalue(self, ref: FieldRef, base: Operand) -> str:
        index = None if ref.index is None else self.expr_text(ref.index)
        return rop_layouts.member_access(self.program.layouts, ref, self.expr_text(base),
                                         index)

    def field_op_type(self, e: Call) -> Type | None:
        """The type rop_check gives a field operation (type_of_field_op)"""
        lays = self.program.layouts
        if e.callee == LOAD_FIELD:
            ref = e.args[1]
            assert isinstance(ref, FieldRef)
            f = lays.field(ref.layout, ref.field)
            assert f is not None
            return rop_layouts.access_type(f.kind, ref.index is not None)
        if e.callee == AS:
            assert isinstance(e.args[1], Name)
            return LayoutType(e.args[1].name)
        if e.callee == INLINE_VALUES:
            return LayoutType("InlineValues")
        if e.callee in rop_layouts.SLOT_STORES:
            return rop_layouts.SLOT_STORES[e.callee].result
        if e.callee == rop_layouts.UNICODE_ENTRY:
            return LayoutType("UnicodeEntry")
        if e.callee == rop_layouts.GENERAL_ENTRY:
            return LayoutType("DictKeyEntry")
        if e.callee == rop_layouts.MANAGED_DICT:
            return LayoutType("Dict")
        if e.callee in rop_layouts.SLOT_VIEWS:
            return rop_layouts.SLOT_VIEWS[e.callee].result
        if e.callee == FB_LOAD:
            t = self.type_of(e.args[0])
            lay = lays.of_schema_type(t)
            assert lay is not None and isinstance(e.args[1], Name)
            f = lays.field(lay.name, e.args[1].name)
            assert f is not None
            return rop_layouts.access_type(f.kind, False)
        if e.callee == TYPE_OBJECT:
            return LayoutType("Type")
        if e.callee in COMPARES:
            return ScalarType(Scalar.Bool)
        if e.callee in rop_layouts.ARITH:
            return ScalarType(Scalar.Size)
        if e.callee == rop_layouts.CAST:
            return ScalarType(Scalar.Size)
        if e.callee in rop_layouts.MEM_LOADS:
            return ScalarType(Scalar.U64)
        if e.callee in rop_layouts.MEM_STORES or e.callee == rop_layouts.MEM_PREFETCH:
            return ScalarType(Scalar.Unit)
        if e.callee == INIT_FIELD:
            return ScalarType(Scalar.Unit)
        if e.callee == MAKE_RECIPE:
            ref = e.args[0]
            assert isinstance(ref, FieldRef)
            return SchemaType(SchemaCtor.Recipe, lays.by_name[ref.layout].schema)
        return None

    def object_text(self, e: Operand) -> str:
        """The object pointer of a value that is an object: a layout view
        is one already"""
        text = self.expr_text(e)
        if self.type_of(e) in (HandleType(Handle.B), HandleType(Handle.O)):
            return f"PyValue_AsKnownObjectBorrow({text})"
        return text

    def field_op_expr(self, e: Call) -> str:
        """A field load (a member read; a relaxed atomic one for an
        `atomic` or `shared` field), a typed view (a cast), a feedback load, a static type
        object or a compare"""
        lays = self.program.layouts
        if e.callee == LOAD_FIELD:
            base, ref = e.args
            assert isinstance(ref, FieldRef)
            f = lays.field(ref.layout, ref.field)
            assert f is not None
            lvalue = self.field_lvalue(ref, base)
            kind = rop_layouts.element_kind(f.kind, ref.index is not None)
            if isinstance(kind, InlineKind):
                return f"(&{lvalue})"
            if f.mutability is Mutability.atomic and ref.index is not None:
                # The array pointer is the atomic field; its elements are
                # read plainly, as PyList_GET_VALUE does
                assert isinstance(f.kind, PtrKind)
                member = self.field_lvalue(replace(ref, index=None), base)
                lvalue = (f"{rop_layouts.atomic_macro(f.kind, 'LOAD')}({member})"
                          f"[{self.expr_text(ref.index)}]")
            elif f.mutability is Mutability.atomic:
                macro = rop_layouts.atomic_macro(kind, "LOAD")
                if macro is None:
                    raise Unsupported(f"{self.arm.name}: no relaxed load of {ref.path}")
                lvalue = f"{macro}({lvalue})"
            elif f.mutability is Mutability.shared:
                access = rop_layouts.shared_access(kind, "LOAD")
                if access is None or ref.index is not None:
                    raise Unsupported(f"{self.arm.name}: no relaxed load of {ref.path}")
                lvalue = f"{access}(&{lvalue})"
            elif f.mutability is Mutability.acquire:
                macro = rop_layouts.atomic_macro(kind, "LOAD", "ACQUIRE")
                if macro is None or ref.index is not None:
                    raise Unsupported(f"{self.arm.name}: no acquire load of {ref.path}")
                lvalue = f"{macro}({lvalue})"
            if f.cast is not None:
                # The member points to an ancestor's struct; the invariant of
                # the cast clause makes it the field's
                lvalue = f"(({rop_layouts.ctype_of(lays, kind)})({lvalue}))"
            return f"PyValue_Borrow({lvalue})" if isinstance(kind, WordKind) else lvalue
        if e.callee == AS:
            base, target = e.args
            assert isinstance(target, Name)
            ctype = lays.by_name[target.name].ctype
            return f"(({ctype} *)({self.object_text(base)}))"
        if e.callee in rop_layouts.SLOT_VIEWS:
            o, r = e.args
            recipe = lays.of_schema_type(self.type_of(r))
            assert recipe is not None
            offset = lays.field(recipe.name, "offset")
            assert offset is not None
            return rop_layouts.SLOT_VIEWS[e.callee].c.format(
                o=self.expr_text(o), off=f"({self.expr_text(r)}).{offset.member}")
        if e.callee in rop_layouts.SLOT_STORES:
            o, r, x = e.args
            recipe = lays.of_schema_type(self.type_of(r))
            assert recipe is not None
            offset = lays.field(recipe.name, "offset")
            assert offset is not None
            return rop_layouts.SLOT_STORES[e.callee].c.format(
                o=self.expr_text(o), off=f"({self.expr_text(r)}).{offset.member}",
                x=self.expr_text(x))
        if e.callee == INLINE_VALUES:
            (base,) = e.args
            return f"_PyObject_InlineValues((PyObject *)({self.expr_text(base)}))"
        if e.callee == rop_layouts.UNICODE_ENTRY:
            k, i = (self.expr_text(a) for a in e.args)
            return f"(DK_UNICODE_ENTRIES((PyDictKeysObject *)({k})) + ({i}))"
        if e.callee == rop_layouts.GENERAL_ENTRY:
            k, i = (self.expr_text(a) for a in e.args)
            return f"(DK_ENTRIES((PyDictKeysObject *)({k})) + ({i}))"
        if e.callee == rop_layouts.MANAGED_DICT:
            (base,) = e.args
            return f"_PyObject_GetManagedDict((PyObject *)({self.expr_text(base)}))"
        if e.callee == FB_LOAD:
            base, name = e.args
            assert isinstance(name, Name)
            t = self.type_of(base)
            assert isinstance(t, SchemaType)
            lay = lays.of_schema_type(t)
            assert lay is not None
            f = lays.field(lay.name, name.name)
            assert f is not None
            arrow = "->" if t.ctor is SchemaCtor.Fb else "."
            text = f"({self.expr_text(base)}){arrow}{f.member}"
            if isinstance(f.kind, GuardedKind):
                return f"_PyValueGuarded_Load({text})"
            return f"(&{text})" if isinstance(f.kind, InlineKind) else text
        if e.callee == TYPE_OBJECT:
            (arg,) = e.args
            assert isinstance(arg, Name)
            return f"(&{BuiltinType[arg.name].value})"
        if e.callee == MAKE_RECIPE:
            # A compound literal: the fields it does not name are zero
            ref = e.args[0]
            assert isinstance(ref, FieldRef)
            members = []
            for r, v in zip(e.args[0::2], e.args[1::2]):
                assert isinstance(r, FieldRef)
                f = lays.field(r.layout, r.field)
                assert f is not None
                text = self.expr_text(v)
                members.append(f".{f.member} = " + (f"*({text})" if isinstance(
                    f.kind, (InlineKind, GuardedKind)) else text))
            return f"(({lays.by_name[ref.layout].ctype}){{{', '.join(members)}}})"
        if e.callee in rop_layouts.ARITH:
            return self.arith_expr(e, None)
        if e.callee == rop_layouts.CAST:
            return self.expr_text(e.args[0])
        if e.callee in rop_layouts.MEM_LOADS:
            return self.mem_load_expr(e, None)
        a, b = (self.expr_text(x) for x in e.args)
        if e.callee in rop_layouts.ORDERED:
            ctype, op = rop_layouts.ORDERED[e.callee]
            return f"(({ctype})({a}) {op} ({ctype})({b}))"
        t0, t1 = self.type_of(e.args[0]), self.type_of(e.args[1])
        ptr_types = (HandleType(Handle.Obj), HandleType(Handle.Name))
        c0 = (lays.by_name[t0.layout].ctype if isinstance(t0, LayoutType)
              else ("PyObject" if t0 in ptr_types else None))
        c1 = (lays.by_name[t1.layout].ctype if isinstance(t1, LayoutType)
              else ("PyObject" if t1 in ptr_types else None))
        if c0 is not None and c1 is not None and c0 != c1:
            return f"((const void *)({a}) {'==' if e.callee == 'arith.Eq' else '!='} (const void *)({b}))"
        return f"({a} {'==' if e.callee == 'arith.Eq' else '!='} {b})"

    def lower_store_field(self, s: Let) -> None:
        """obj.StoreField: a member write; an owner word yields the owner it
        displaces"""
        base, ref, v = s.value.args
        assert isinstance(ref, FieldRef)
        f = self.program.layouts.field(ref.layout, ref.field)
        assert f is not None
        lvalue = self.field_lvalue(ref, base)
        kind = rop_layouts.element_kind(f.kind, ref.index is not None)
        value = self.expr(v)
        if isinstance(kind, WordKind) and kind.owned:
            element = f.mutability is Mutability.atomic and ref.index is not None
            if element:
                # The array pointer is the atomic field.  A writer holds the
                # owner's lock, so the displaced word is read plainly; the new
                # word is published with a release store, for the readers
                # that load the elements without the lock (upstream's
                # FT_ATOMIC_STORE_PTR_RELEASE of _STORE_SUBSCR_LIST_INT)
                member = self.field_lvalue(replace(ref, index=None), base)
                lvalue = (f"{rop_layouts.atomic_macro(f.kind, 'LOAD')}({member})"
                          f"[{self.expr_text(ref.index)}]")
            elif f.mutability in (Mutability.atomic, Mutability.shared, Mutability.acquire):
                raise Unsupported(f"{self.arm.name}: an atomic owner word {ref.path}")
            if isinstance(v, Nat) and v.value == 0:
                value = "PyValue_NULL"
            self.declare(self.local(s.name), "PyValue")
            self.emit(f"{s.name} = {lvalue};")
            if ref.layout == "List" and ref.field == "items" and ref.index is not None:
                self.emit(
                    f"_PyList_MaintainTracking({self.expr(base)}, PyValue_Borrow({value}));"
                )
            if element:
                self.emit(f"_PyValueSlot_StoreRelease(&{lvalue}, {value});")
            else:
                self.emit(f"{lvalue} = {value};")
            # The store check of a home (Py_DEBUG only)
            self.emit(f"_PyValue_CheckHome({lvalue});")
            return
        if f.mutability is Mutability.atomic:
            macro = rop_layouts.atomic_macro(kind, "STORE")
            if macro is None:
                raise Unsupported(f"{self.arm.name}: no relaxed store of {ref.path}")
            self.emit(f"{macro}({lvalue}, {value});")
            return
        if f.mutability is Mutability.shared:
            access = rop_layouts.shared_access(kind, "STORE")
            if access is None or ref.index is not None:
                raise Unsupported(f"{self.arm.name}: no relaxed store of {ref.path}")
            self.emit(f"{access}(&{lvalue}, {value});")
            return
        if f.mutability is Mutability.acquire:
            macro = rop_layouts.atomic_macro(kind, "STORE", "RELEASE")
            if macro is None or ref.index is not None:
                raise Unsupported(f"{self.arm.name}: no release store of {ref.path}")
            self.emit(f"{macro}({lvalue}, {value});")
            return
        self.emit(f"{lvalue} = {value};")

    def lower_init_field(self, s: Let) -> None:
        """obj.InitField: a plain member write into an allocation that no
        one else sees yet"""
        base, ref, v = s.value.args
        assert isinstance(ref, FieldRef)
        f = self.program.layouts.field(ref.layout, ref.field)
        assert f is not None
        kind = rop_layouts.element_kind(f.kind, ref.index is not None)
        value = self.expr(v)
        if isinstance(kind, PtrKind) and isinstance(v, Nat):
            value = "NULL"
        elif isinstance(kind, PtrKind):
            if kind.own and isinstance(v, Name) and self.current_facts.holds(
                    rop_facts.IS_OBJECT, v.name):
                # The owner's count moves into the pointer; an owner that is
                # proven an object needs no test of its word
                value = f"_PyValue_ObjectOwnerSteal({value})"
            elif kind.own:
                value = f"PyValue_AsKnownObjectSteal({value})"
            stored = PtrKind(LayoutRef(f.cast)) if f.cast is not None else kind
            value = f"({rop_layouts.ctype_of(self.program.layouts, stored)})({value})"
        lvalue = self.field_lvalue(ref, base)
        self.emit(f"{lvalue} = {value};")
        if isinstance(kind, WordKind) and kind.owned:
            # The store check of a home (Py_DEBUG only)
            self.emit(f"_PyValue_CheckHome({lvalue});")

    def maybe_take(self, arg: Operand, evict: bool = False) -> str:
        """own.Take x : Maybe<O>: the owner of a home that may be vacant; a
        local keeps its binding and counts it, if it has one"""
        assert isinstance(arg, Name)
        load, take = self.home_load(arg.name), self.home_take(arg.name)
        self.acquired.add(arg.name)
        if evict:
            return take
        fixed = self.is_local(arg.name)
        if fixed is not None:
            return f"PyValue_XDUP({load})" if fixed else take
        return f"({self.flag_test(arg.name)} ? PyValue_XDUP({load}) : {take})"

    def call_expr(self, e: Call) -> str:
        if e.callee in rop_layouts.FIELD_OPS:
            return self.field_op_expr(e)
        if e.callee == FRAME_ALLOCATE:
            t, n = (self.expr_text(a) for a in e.args)
            return f"_PyThreadState_PushFrameUnchecked({t}, (int)({n}))"
        if e.callee == FRAME_DEPARTED:
            # Its DTrace probe reads the departing frame's pc
            self.escape()
            return f"IR_DEPARTED({self.expr_text(e.args[0])})"
        if e.callee == "frame.Use":
            (arg,) = e.args
            assert isinstance(arg, Name)
            return f"PyValue_Borrow({self.home_load(arg.name)})"
        if e.callee == "own.Dup":
            (arg,) = e.args
            return f"PyValue_DUP({self.expr_text(arg)})"
        if e.callee in (LOCK, UNLOCK):
            # The object's try-lock (free-threaded; 1 and nothing with the GIL)
            (arg,) = e.args
            return (f"{'LOCK_OBJECT' if e.callee == LOCK else 'UNLOCK_OBJECT'}"
                    f"({self.object_text(arg)})")
        if e.callee == "own.Close":
            # A close drains the finalizers its zero path queued
            (arg,) = e.args
            return f"_PyValue_XCloseDraining({self.expr_text(arg)})"
        if e.callee == "own.Evict":
            # The owner of a local, which is left vacant
            (arg,) = e.args
            assert isinstance(arg, Name)
            self.acquired.add(arg.name)
            return self.home_take(arg.name)
        if e.callee == "own.Take":
            # The owner of a dying source: a local keeps its binding, so the
            # instruction takes a count of its own; a temporary gives its own
            (arg,) = e.args
            assert isinstance(arg, Name)
            load, take = self.home_load(arg.name), self.home_take(arg.name)
            self.acquired.add(arg.name)
            fixed = self.is_local(arg.name)
            if fixed is not None:
                return f"PyValue_DUP({load})" if fixed else take
            return f"({self.flag_test(arg.name)} ? PyValue_DUP({load}) : {take})"
        if e.callee == "val.Unwrap":
            (arg,) = e.args
            return self.expr_text(arg)
        if e.callee == "frame.Slot":
            (arg,) = e.args
            assert isinstance(arg, Name)
            return f"(uint16_t){self.home_index(arg.name)}"
        if e.callee == "frame.DiscardSlot":
            return "(uint16_t)_PyFrame_DiscardSlot(frame)"
        if e.callee == "val.Count":
            (arg,) = e.args
            assert isinstance(arg, Name)
            if self.is_span(arg):
                return f"(Py_ssize_t){self.field(arg.name)}"
            return f"{arg.name}.count"
        if e.callee == "fb.Candidate":
            arm = e.args[0]
            assert isinstance(arm, Name)
            members = self.program.member_sets.get(arm.name)
            if members is None:
                return "ROP_HANDLER_" + arm.name.replace(".", "_")
            # The member arm for this word's operand, which a word of another
            # family that installs the arm (AppendText's Binary arms) holds too
            mine = next((p.type for p in self.family.params if p.name == members.operand),
                        None)
            if mine != EnumType(members.enum):
                raise Unsupported(f"{self.arm.name}: candidate({arm.name}) needs the "
                                  f"operand {members.operand}:Enum<{members.enum}>")
            table = "_PyRop_Members_" + arm.name.replace(".", "_")
            return f"{table}[{self.operand_value(members.operand)}]"
        if e.callee == "frame.HasSelf" and isinstance(self.arm, Arm):
            # Read the register-held head word directly instead of reloading
            # this_instr[0] from memory via _PyRop_CallHasSelf, so Clang CSEs
            # it with argument-operand decoding.
            return "_PyIR_CallHasSelf(ir_word)"
        x = self.program.externs.get(e.callee)
        if x is None or x.c is None:
            raise Unsupported(f"{self.arm.name}: {e.callee} has no C body (pending)")
        if x.kind is RowKind.constant:
            assert isinstance(x.result, Returns)
            return f"(({c_type(x.result.type, self.program.layouts)})({x.c.symbol}))"
        conv = CONVENTIONS[x.c.convention]
        if not conv.single:
            raise Unsupported(f"{self.arm.name}: {e.callee} has cases; use a call")
        if row_reads_pc(x):
            self.escape(row_sets_pc(x))
        args = self.c_args(e.args, x.params)
        return scoped_call(x, f"{self.row_symbol(x)}({', '.join(args)})")

    # Statements

    def lower(self) -> Lowering:
        self.blocks = switch_chains(self.program, self.blocks, self.info.order,
                                    self.info.types, {label for label, _ in self.trails})
        # A transfer row's callee performs the exits of its edges' blocks
        self.transfer_blocks = {
            e.target.label for b in self.blocks.values()
            if isinstance(b.term, CallTerm) and is_transfer(self.program, b.term.callee)
            for e in b.term.edges}
        self.acquired_in = acquired_on_entry(self.program, self.blocks)
        self.cold_blocks = cold_blocks(self.info, self.transfer_blocks)
        self.check_cold_complete()
        order = [label for label in self.layout() if label not in self.transfer_blocks]
        # The declared regions (`outline`) and the cold ones
        self.outline_heads = (
            {label for label, b in self.blocks.items() if b.outline}
            if self.outline_cold_regions else set())
        self.cold_heads = self.outline_heads | (
            cold_heads(self.program, self.info, self.cold_blocks)
            if self.outline_cold_regions else set())
        spans: dict[str, tuple[int, int]] = {}
        if self.fixed_local:
            # The member's word: an install that bypassed the generated row
            # (_PyIR_LocalsArm) fails here in a build with assert() on
            flags = [f"IR_F_LOCAL_{self.slot(n).name}" for n in self.fixed_local]
            bits = [f"IR_F_LOCAL_{self.slot(n).name}" for n, l in self.fixed_local.items() if l]
            self.emit(f"assert((ir_word & ({' | '.join(flags)})) == "
                      f"({' | '.join(bits) or '0'}));")
        if isinstance(self.arm, Arm):
            for line in self.entry_asserts():
                self.emit(line)
        for i, label in enumerate(order):
            self.next_label = order[i + 1] if i + 1 < len(order) else None
            start = len(self.lines)
            self.lower_block(self.blocks[label], label)
            spans[label] = (start, len(self.lines))
        assert not self.pending_closes, self.arm.name
        for b in self.blocks.values():
            for p in b.params:
                t = c_type(p.type, self.program.layouts)
                if t is not None:
                    self.declare(self.local(p.name), t)
        self.resolve_publish()
        if self.cold_heads:
            self.lines = self.outline_cold(order, spans)
        if (isinstance(self.arm, Arm) and not self.arm.observes and
                (self.generic.get(self.arm.family) == self.arm.name.replace(".", "_")
                 or self.arm.name in REJOIN_NON_GENERIC_ARMS)):
            self.lines = [rejoin(line) for line in self.lines]
        for c in self.cold:
            c.body = [line for line in c.body if line != ""]
        body = []
        for line in self.lines:
            if line != "":
                body.append(line)
        body = self.drop_unused_labels(body)
        if isinstance(self.arm, Arm):
            generic = self.generic.get(self.arm.family)
            if generic is not None:
                for c in self.cold:
                    if any("goto ir_miss;" in line for line in c.body):
                        c.body += ["ir_miss:", f"    JUMP_TO_PREDICTED({generic});"]
                if any("goto ir_miss;" in line for line in body):
                    body += ["ir_miss:", f"    JUMP_TO_PREDICTED({generic});"]
        return Lowering(self.arm.name, self.enc.words, self.payload_words(),
                        self.span_words(),
                        self.decls,
                        body,
                        self.cold, self.publish_entry)

    def check_cold_complete(self) -> None:
        """A block of the arm's own graph from which every path ends in a
        cold exit is cold by the declarations (rop_verify's speculation
        rule), unless the arm's entry is such a block itself"""
        exits = cold_exit_blocks(self.info)
        if "entry" in exits:
            return
        own = {b.label for b in self.arm.graph.blocks}
        missed = sorted((exits & own) - self.cold_blocks - self.transfer_blocks)
        assert not missed, (f"{self.arm.name}: blocks {', '.join(missed)} lead only to "
                            "cold exits but no declared cold edge enters them")

    def resolve_publish(self) -> None:
        """Rule HT-R1: the frame's pc (instr_ptr) is published at the arm's
        escape points, not on entry.  A block that every path reaches after
        an escape point does not publish; one that some path reaches without
        one publishes before its first, unless another path into it passed
        a row that may have set the pc, which a second store would
        overwrite: then the arm publishes on entry, as before.  A
        completion runs with the pc at its site already.  The marks become
        IR_PUBLISH_IP() or empty lines, which keeps the block spans of
        outline_cold."""
        succs = {label: successors(b.term)
                 for label, b in self.blocks.items()}
        preds: dict[str, list[str]] = {label: [] for label in self.blocks}
        for label, ss in succs.items():
            for s_ in ss:
                preds[s_].append(label)
        reach, todo = set(), ["entry"]
        while todo:
            label = todo.pop()
            if label not in reach:
                reach.add(label)
                todo.extend(succs[label])
        # sets: some path into the block passed a row that may set the pc;
        # must: every path passed an escape point
        sets = {label: False for label in self.blocks}
        must = {label: label != "entry" for label in self.blocks}
        changed = True
        while changed:
            changed = False
            for label in reach - {"entry"}:
                ps = [p for p in preds[label] if p in reach]
                m = any(sets[p] or p in self.sets_pc for p in ps)
                n = bool(ps) and all(must[p] or p in self.escaped for p in ps)
                if (m, n) != (sets[label], must[label]):
                    sets[label], must[label] = m, n
                    changed = True
        mixed = any(sets[b] and not must[b] for b in self.escaped if b in reach)
        self.publish_entry = mixed or not self.outline_cold_regions
        for i, line in enumerate(self.lines):
            if line.startswith(PUBLISH_MARK):
                keep = not self.publish_entry and not must[line[len(PUBLISH_MARK):]]
                self.lines[i] = "IR_PUBLISH_IP();" if keep else ""

    def outline_cold(self, order: list[str], spans: Mapping[str, tuple[int, int]]) -> list[str]:
        """Each cold region (cold_heads), and each declared one
        (`outline`), becomes a function of the evaluator's type, which the arm tail-calls at the region's head
        (IR_OUTLINE_GOTO, IR_OUTLINE_HOT_GOTO): the arm's hot path keeps no
        copy of it, and a stencil of the baseline JIT reaches the one in the
        binary.  The function is the arm's own text from the head: the
        arm's declarations, the region's blocks, and the locals that the
        code before the head set and the region reads, which it leaves in
        the activation.  It decodes the word again, from this_instr.  A
        region that reaches another region's head tail-calls that one's
        function there, as the arm does.  The blocks after a transfer run
        in the arm's completions, not in the arm: no region holds them."""
        succs = {label: [t for t in successors(b.term)
                         if t not in self.transfer_blocks]
                 for label, b in self.blocks.items()}
        heads = self.cold_heads

        def reach(start: str, stop: set[str]) -> set[str]:
            return reachable([start], succs.__getitem__, stop)

        def text(label: str) -> list[str]:
            start, end = spans[label]
            return self.lines[start:end]

        first = spans[order[0]][0]
        prelude = self.lines[:first]
        types = {d.name: d.ctype for d in self.decl_list}
        functions: dict[str, ColdRegion] = {}

        def name_of(label: str) -> str:
            kind = "Out" if label in self.outline_heads else "Cold"
            return f"{kind}_{self.prefix.removeprefix('rop_')}_{label}"

        def emit(start: str | None) -> list[str]:
            """The text that runs from start (the arm's entry, None, or a
            head), with a tail call at every other head it reaches"""
            stop = heads - {start} if start is not None else heads
            region = reach(start or "entry", stop)
            lines: list[str] = []
            for label in order:
                if label not in region:
                    continue
                if label not in stop:
                    lines += text(label)
                    continue
                enter(label)
                c = functions[label]
                # The lines that a fallthrough into the head ran stay
                head_lines = text(label)
                marker = f"{self.label(label)}:"
                at = head_lines.index(marker) if marker in head_lines else -1
                lines += head_lines[:at + 1]
                if c.live:
                    lines.append(f"{{ rop_in_{c.name} *ir_in = IR_OUTLINE_IN(rop_in_{c.name});")
                    lines += [f"  ir_in->{n} = {n};" for _, n in c.live]
                    lines.append("}")
                goto = "IR_OUTLINE_HOT_GOTO" if c.hot else "IR_OUTLINE_GOTO"
                lines.append(f"{goto}({c.name});")
            return lines

        def enter(label: str) -> None:
            if label in functions:
                return
            whole = reach(label, set())
            needed = live_in(label, whole, succs, {lb: text(lb) for lb in whole},
                             self.label)
            # Set before the head: in the code of the blocks outside its region
            outside = set(c_names(prelude + [
                line for lb in order if lb not in whole for line in text(lb)]))
            live = [(types[n], n) for n in types
                    if n in needed and n in outside and not types[n].endswith("const")]
            c = ColdRegion(name_of(label), self.label(label), live, [],
                           hot=label in self.outline_heads)
            functions[label] = c
            body = ([] if label == "entry" else [f"goto {self.label(label)};"]) + emit(label)
            c.body = [rejoin(line) for line in self.drop_unused_labels(body)]
            verify_outlined_region_exits(c.name, c.body)

        arm_lines = prelude + emit(None)
        self.cold = [functions[label] for label in order if label in functions]
        return arm_lines

    def payload_words(self) -> str | None:
        """An argument descriptor's homes follow the operand words, four to
        a word, as many as its count field says"""
        args = [p for p in self.enc.placements
                if self.is_vector(p.operand) and p.slots]
        if not args:
            return None
        (p,) = args
        return (f"(({self.field(p.operand)} + IR_OPERANDS_PER_WORD - 1) / "
                "IR_OPERANDS_PER_WORD)")

    def span_words(self) -> str | None:
        """The words of a span instruction: the head, its fixed operand
        words, and the elements past the head's free fields, four to a word.
        The head holds at most three elements, so the dividend is never
        negative."""
        counts = [self.field(n) for n in self.placements if self.is_span_operand(n)]
        if not counts:
            return None
        nhead = len(self.enc.elements)
        assert nhead <= 3, self.arm.name
        total = " + ".join(counts)
        return (f"{1 + self.enc.words} + ({total} + {3 - nhead}) / "
                "IR_OPERANDS_PER_WORD")

    def drop_unused_labels(self, lines: list[str]) -> list[str]:
        text = "\n".join(lines)
        out = []
        for line in lines:
            if line.endswith(":") and not line.startswith(" "):
                if (f"goto {line[:-1]};" not in text
                        and f", {line[:-1]});" not in text):
                    continue
            out.append(line)
        return out

    def label(self, block: str) -> str:
        return f"{self.prefix}_{block}"

    def layout(self) -> list[str]:
        """Hot blocks first: follow each terminator's likely way out, else
        its first-declared way out that is not cold, then the rest in
        reverse postorder"""
        done: list[str] = []
        seen: set[str] = set()

        def ways_out(label: str) -> list[str]:
            t = self.blocks[label].term
            if not isinstance(t, (Branch, CallTerm, Match)):
                return successors(t)
            ways = [e for e in term_edges(t) if e.target is not None]
            ways.sort(key=lambda e: (e.freq is not Freq.likely,
                                     is_cold_edge(e) or e.target.label in self.cold_blocks))
            return [e.target.label for e in ways]

        def trace(label: str) -> None:
            while label not in seen:
                seen.add(label)
                done.append(label)
                nxt = [s for s in ways_out(label) if s not in seen]
                if not nxt:
                    return
                label = nxt[0]
        trace("entry")
        for label in self.info.order:
            if label in self.blocks:
                trace(label)
        return done

    def _all_preds_call_python(self, label: str) -> bool:
        """Whether every path from ^entry to `label` passes a CallTerm that
        already escapes (runs_python), so the pc is already published."""
        preds_of: dict[str, list[str]] = {lb: [] for lb in self.blocks}
        for lb, b in self.blocks.items():
            for s in successors(b.term):
                if s in preds_of:
                    preds_of[s].append(lb)
        seen: set[str] = set()
        todo = list(preds_of.get(label, ()))
        if not todo:
            return False
        while todo:
            cur = todo.pop()
            if cur in seen:
                continue
            seen.add(cur)
            t = self.blocks[cur].term
            if isinstance(t, CallTerm):
                x = self.program.externs.get(t.callee)
                if x is not None and Effect.runs_python in x.contract.effect_set:
                    continue
            if cur == "entry":
                return False
            ps = preds_of.get(cur, ())
            if not ps:
                return False
            todo.extend(ps)
        return True

    def lower_block(self, block, label: str) -> None:
        self.cur_label = label
        if label != "entry":
            self.emit(f"{self.label(label)}:")
        # An acquire() takes the owner on its own path only
        self.acquired = set(self.acquired_in[label])
        operands = {p.name: p.type for p in self.family.params}
        self.spent_retire_pairs = find_spent_retire_pairs(
            self.blocks, block, operands,
            lambda n: self.is_span_operand(n) or self.is_vector(n))
        self.spent_retire_mode: dict[str, str] = {}
        for i, s in enumerate(block.stmts):
            self.at = (label, (i,))
            self.current_facts = self.info.facts_at(self.at)
            self.lower_stmt(s)
        self.lower_term(block, label)

    def lower_stmt(self, s) -> None:
        if isinstance(s, Let):
            self.lower_let(s)
        elif isinstance(s, Guard):
            # check_edges: a cold miss when the condition fails
            self.emit(f"if (Py_UNLIKELY({negate(self.expr(s.cond))})) {{")
            self.emit(f"    {self.miss()}")
            self.emit("}")
        elif isinstance(s, Publish):
            self.lower_publish(s)
        elif isinstance(s, Each):
            self.lower_each(s)
        else:
            raise Unsupported(f"{self.arm.name}: statement {s}")

    def lower_each(self, s: Each) -> None:
        """cf.Each: a C loop over the index; the bounds are values read
        before it (rop_verify.check_bound)"""
        lo, hi = self.expr(s.lo), self.expr(s.hi)
        k = self.local(s.index)
        self.declare(k, "Py_ssize_t")
        self.emit(f"for ({k} = {lo}; {k} < (Py_ssize_t)({hi}); {k}++) {{")
        label, path = self.at
        for j, b in enumerate(s.body):
            if isinstance(b, Let) and value_macro(self.program, b.value) is not None:
                raise Unsupported(f"{self.arm.name}: the macro {b.value.callee} in a "
                                  "cf.Each body")
            self.at = (label, path + (j,))
            self.current_facts = self.info.facts_at(self.at)
            self.lower_stmt(b)
        self.at = (label, path)
        self.emit("}")

    def lower_take_range(self, s: Let) -> None:
        """own.TakeRange: the owners of an Args operand's range, read one
        operand word per IR_OPERANDS_PER_WORD operands (_PyRop_TakeRange),
        or of a span's homes from its element first (_PyEval_rop_take_items)"""
        base, ref, span, first, n = s.value.args
        assert isinstance(ref, FieldRef) and isinstance(span, Name)
        dest = f"&{self.field_lvalue(replace(ref, index=None), base)}[{self.expr(ref.index)}]"
        count = f"(int)({self.expr(n)})"
        if self.is_vector(span.name):
            self.emit(f"_PyRop_TakeRange(frame, {self.operand_value(span.name)}, "
                      f"(int)({self.expr(first)}), {count}, {dest});")
            return
        if not self.is_span_operand(span.name):
            raise Unsupported(f"{self.arm.name}: {TAKE_RANGE} of {span.name}, which is "
                              "neither an Args nor a span operand")
        geometry = self.span(span.name)[1:]
        if not (isinstance(first, Nat) and first.value == 0):
            self.emit(f"{geometry}.first += (int)({self.expr(first)});")
        self.emit(f"assert({count} <= {geometry}.count);")
        self.emit(f"{geometry}.count = {count};")
        self.emit(f"_PyRop_TakeItemsFast(&{geometry}, {dest});")

    def lower_let(self, s: Let) -> None:
        if (s.value.callee == "own.Take" and s.name in self.spent_retire_pairs):
            x = self.spent_retire_pairs[s.name]
            self.acquired.add(x)
            fixed = self.is_local(x)
            if fixed is True:
                self.spent_retire_mode[s.name] = "skip"
                return
            if self.current_facts.uncounted(x):
                self.spent_retire_mode[s.name] = "skip"
                self.emit_temporary(self.local_flag(x),
                                    self.home_write(x, "PyValue_NULL"))
                return
            if fixed is False:
                self.declare(self.local(s.name), "PyValue")
                self.emit(f"{s.name} = {self.home_take(x)};")
                self.spent_retire_mode[s.name] = "always"
                return
            self.declare(self.local(s.name), "PyValue", "PyValue_NULL")
            self.emit_temporary(self.local_flag(x),
                                f"{s.name} = {self.home_take(x)};")
            self.spent_retire_mode[s.name] = "maybe"
            return
        if (s.value.callee == "own.Close" and len(s.value.args) == 1
                and isinstance(s.value.args[0], Name)
                and s.value.args[0].name in self.spent_retire_mode):
            tname = s.value.args[0].name
            mode = self.spent_retire_mode[tname]
            if mode == "skip":
                return
            if (mode == "always" or self.cur_label in self.escaped
                    or self.arm.completion is not None
                    or (self.cur_label is not None
                        and self._all_preds_call_python(self.cur_label))):
                self.escape()
                self.emit(f"_PyValue_XCloseDraining({tname});")
                self.emit("ROP_MARK_DRAINED();")
                return
            self.emit(f"if (Py_UNLIKELY(!PyValue_IsNull({tname}))) {{")
            if self.cur_label is not None:
                self.lines.append(PUBLISH_MARK + self.cur_label)
            self.emit(f"    _PyValue_XCloseDraining({tname});")
            self.emit("    ROP_MARK_DRAINED();")
            self.emit("}")
            return
        if (s.value.callee in ("own.Take", "frame.Use") and isinstance(s.value.args[0], Name)
                and self.is_span(s.value.args[0])):
            # A value span: gathered where the next call takes it
            operand = s.value.args[0].name
            self.value_spans[s.name] = (s.value.callee, operand)
            if s.value.callee == "own.Take":
                self.acquired.add(operand)
            return
        if s.value.callee == STORE_FIELD:
            self.lower_store_field(s)
            return
        if s.value.callee == INIT_FIELD:
            self.lower_init_field(s)
            return
        if s.value.callee == TAKE_RANGE:
            self.lower_take_range(s)
            return
        if s.value.callee in rop_layouts.MEM_STORES or s.value.callee == rop_layouts.MEM_PREFETCH:
            self.lower_mem_stmt(s)
            return
        t = c_type(s.type, self.program.layouts)
        x = self.program.externs.get(s.value.callee)
        text = self.expr(s.value, s.type)
        if t is None:
            # A Unit or a token: the row runs for its effect
            self.emit(f"{text};")
            if x is not None:
                self.emit_post_call_drain(x)
            return
        self.declare(self.local(s.name), t)
        self.emit(f"{s.name} = {text};")
        if x is not None:
            self.emit_post_call_drain(x)

    def emit_post_call_drain(self, x: Extern) -> None:
        if x.name == BRANCH_EVENT_ROW:
            self.emit("_PyFinalizerQueue_DrainPending(tstate);")
            self.emit("ROP_CLEAR_DRAINED();")
        elif drains(x):
            self.emit("ROP_LEAF_DRAIN();")
        elif x.name == DRAIN_ROW:
            self.emit("ROP_MARK_DRAINED();")

    def miss(self) -> str:
        generic = self.generic.get(self.arm.family)
        if generic is None:
            return f"ROP_NO_GENERIC({self.arm.family});"
        # Consolidate all miss edges onto one local label at the end of the
        # handler (with IR_NO_COND_TAILCALL inside JUMP_TO_PREDICTED) so Clang
        # emits compact local branches instead of external conditional
        # tail-calls that break BOLT -split-functions fallthrough accounting.
        return "goto ir_miss;"

    # Publication

    def lower_publish(self, s: Publish) -> None:
        facts = self.current_facts
        # The homes are cleared in operand order; the closes that follow keep
        # the order of the debts
        operands = {p.name: p.type for p in self.family.params}
        s = replace(s, debts=expand_debts(s.debts, operands))
        order = [h for name in self.placements for h in expand_group(name, operands)]
        spent = sorted((d for d in s.debts if d.kind is DebtKind.spent),
                       key=lambda d: order.index(d.subject))
        olds = [d for d in s.debts if d.kind is DebtKind.old]
        # d[] = v: _PyRop_PublishItems writes v's items into d's homes with
        # the arm's constant span geometry and discharges old(d), retiring any
        # staging hold or taken temporary source before destination finalizers
        # run and finishing sequentially if any displaced value hits refcount 0
        stored = {b.target: b.value.name for b in s.bindings if b.owners}
        vectors = [b for b in s.bindings if b.vector and not b.owners]
        moved = {b.value.name for b in vectors if not b.dup}
        if any(d.kind is DebtKind.spent and self.is_vector(d.subject) for d in s.debts):
            # Call-shaped publish: retire spent argument vector and spent
            # callable in declared order BEFORE loading old(dst) and writing
            # dst so operand finalizers observe the pre-call value of dst and
            # RegCFG StoreElim is sound on Call / CallKw.  A scalar spent
            # callable statically proven finalizer-free (e.g. call.CalleeBound
            # or call.CalleeIsType) is still taken before old(dst) and closed
            # after dst is written so Method-JIT PEA sees no pre-publish close.
            if stored or vectors:
                raise Unsupported(f"{self.arm.name}: vector-retiring publish with span bindings")
            safe_ops = proven_finalizer_free_at_publish(self.arm, self.cur_label or "")
            post_spent: list[str] = []
            for d in s.debts:
                if d.kind is not DebtKind.spent:
                    continue
                if self.is_vector(d.subject):
                    self.escape()
                    self.emit_spend_args("NULL")
                elif self.is_span_operand(d.subject):
                    raise Unsupported(f"{self.arm.name}: vector-retiring publish also spends span {d.subject}")
                elif d.subject in self.acquired or self.is_local(d.subject) is True:
                    continue
                elif facts.uncounted(d.subject):
                    self.emit_temporary(self.local_flag(d.subject),
                                        self.home_write(d.subject, "PyValue_NULL"))
                elif d.subject in safe_ops:
                    owner = "own_" + cname(d.subject)
                    if self.is_local(d.subject) is False:
                        self.declare(owner, "PyValue")
                        self.emit(f"{owner} = {self.home_take(d.subject)};")
                    else:
                        self.declare(owner, "PyValue", "PyValue_NULL")
                        self.emit_temporary(self.local_flag(d.subject),
                                            f"{owner} = {self.home_take(d.subject)};")
                    post_spent.append(owner)
                elif self.is_local(d.subject) is False:
                    owner = "own_" + cname(d.subject)
                    self.declare(owner, "PyValue")
                    self.emit(f"{owner} = {self.home_take(d.subject)};")
                    self.escape()
                    self.emit(f"_PyValue_XCloseDraining({owner});")
                    self.emit("ROP_MARK_DRAINED();")
                else:
                    owner = "own_" + cname(d.subject)
                    self.declare(owner, "PyValue", "PyValue_NULL")
                    flag = self.local_flag(d.subject)
                    self.escape()
                    self.emit(f"if (!(ir_word & {flag})) {{")
                    self.emit(f"    {owner} = {self.home_take(d.subject)};")
                    self.emit(f"    _PyValue_XCloseDraining({owner});")
                    self.emit("    ROP_MARK_DRAINED();")
                    self.emit("}")
            for d in olds:
                if self.is_vacant(d.subject):
                    self.emit(f"assert(PyValue_IsNull(*{self.home(d.subject)}));")
                    continue
                self.declare("old_" + cname(d.subject), "PyValue")
                self.emit(f"old_{cname(d.subject)} = {self.home_load(d.subject)};")
            for b in s.bindings:
                if b.vector:
                    continue
                home = self.home(b.target)
                if isinstance(b.value, Null):
                    self.emit(self.home_write(b.target, "PyValue_NULL"))
                    continue
                self.emit(self.home_write(b.target, self.expr(b.value)))
                check = "Temp" if b.target in self.index_parts else "Home"
                self.emit(f"_PyValue_Check{check}(*{home});")
            for owner in post_spent:
                self.close(owner)
            for d in s.debts:
                if d.kind is DebtKind.owned:
                    self.close(self.expr_text(Name(d.subject)))
                elif d.kind is DebtKind.old and not self.is_vacant(d.subject):
                    self.close(f"old_{cname(d.subject)}")
            return
        owners: dict[str, str | None] = {}
        for b in vectors:
            # A vector binding's runtime moves the pairs in order: the
            # lowering ordered them so that each destination is vacant
            # (_PyRop_MoveInOrder)
            if b.dup:
                self.emit(f"_PyRop_CopyHomes({self.span(b.target)}, {self.span(b.value.name)});")
            else:
                self.emit(f"_PyRop_MoveInOrder({self.span(b.target)}, "
                          f"{self.span(b.value.name)});")
        for d in spent:
            if d.subject in moved:
                continue
            if self.is_span_operand(d.subject):
                # A span's homes close together, after every home is cleared
                # (_PyRop_CloseSpan)
                owners[d.subject] = None
                continue
            if self.is_vector(d.subject):
                # An argument vector's temporaries close after the bindings
                # (_PyRop_SpendArgs), all but a home that a binding now holds
                owners[d.subject] = None
                continue
            if d.subject in self.acquired:
                # acquire() already took the owner or a count of its own
                owners[d.subject] = None
                continue
            if self.is_local(d.subject):
                # A local keeps its value: nothing to clear or close
                owners[d.subject] = None
                continue
            flag = self.local_flag(d.subject)
            if facts.uncounted(d.subject):
                # A value that owns no count: clearing the home retires it
                owners[d.subject] = None
                self.emit_temporary(flag, self.home_write(d.subject, "PyValue_NULL"))
                continue
            owner = "own_" + cname(d.subject)
            self.declare(owner, "PyValue", "PyValue_NULL")
            owners[d.subject] = owner
            self.emit_temporary(flag, f"{owner} = {self.home_take(d.subject)};")
        for d in olds:
            if d.subject in stored:
                continue
            if self.is_vacant(d.subject):
                self.emit(f"assert(PyValue_IsNull(*{self.home(d.subject)}));")
                continue
            self.declare("old_" + cname(d.subject), "PyValue")
            self.emit(f"old_{cname(d.subject)} = {self.home_load(d.subject)};")
        consumed_spent: set[str] = set()
        for target, value in stored.items():
            self.escape()
            own_src = "PyValue_NULL"
            for d in s.debts:
                if (d.kind is DebtKind.spent and d.subject not in moved and
                        d.subject not in consumed_spent and
                        owners.get(d.subject) is not None):
                    own_src = owners[d.subject]
                    consumed_spent.add(d.subject)
                    break
            self.emit(f"if (Py_UNLIKELY(_PyRop_PublishItemsFast({self.span(target)}, &{value}, {own_src}))) {{")
            self.emit("    ROP_MARK_DRAINED();")
            self.emit("}")
        for b in s.bindings:
            if b.vector:
                continue
            home = self.home(b.target)
            if isinstance(b.value, Null):
                self.emit(self.home_write(b.target, "PyValue_NULL"))
                continue
            self.emit(self.home_write(b.target, self.expr(b.value)))
            check = "Temp" if b.target in self.index_parts else "Home"
            self.emit(f"_PyValue_Check{check}(*{home});")
        scalar = [b for b in s.bindings if not b.vector]
        kept = self.home(scalar[0].target) if len(s.bindings) == 1 and scalar else "NULL"
        for d in s.debts:
            if d.kind is DebtKind.spent and d.subject in moved:
                raise Unsupported(f"{self.arm.name}: {d.subject} is moved and spent")
            elif d.kind is DebtKind.owned:
                self.close(self.expr_text(Name(d.subject)))
            elif d.kind is DebtKind.spent and self.is_span_operand(d.subject):
                self.escape()
                self.emit(f"_PyRop_CloseSpan({self.span(d.subject)});")
                self.emit("ROP_MARK_DRAINED();")
            elif d.kind is DebtKind.spent and self.is_vector(d.subject):
                self.escape()
                self.emit_spend_args(kept)
            elif (d.kind is DebtKind.spent and d.subject not in consumed_spent and
                  owners[d.subject] is not None):
                self.close(owners[d.subject])
            elif d.kind is DebtKind.old and d.subject in stored:
                pass
            elif d.kind is DebtKind.old and self.is_vacant(d.subject):
                pass
            elif d.kind is DebtKind.old:
                self.close(f"old_{cname(d.subject)}")

    def emit_spend_args(self, kept: str) -> None:
        """The close of an argument vector's temporaries: fixed-arity call
        arms (refined_lists) know their exact operand count is k or k+1
        (depending on _PyIR_CallHasSelf(ir_word)) and inline the 1..3-arg
        spend path directly; general call arms inline 1..3 operands and fall
        back to _PyRop_SpendArgs4 / _PyRop_SpendArgs for wider calls."""
        if isinstance(self.arm, Arm):
            ref = refined_lists(self.arm)
            for name, k in ref.items():
                if self.is_vector(name) and k in (1, 2):
                    self.emit("if (_PyIR_CallHasSelf(ir_word)) {")
                    self.emit(f"    if (Py_UNLIKELY(_PyRop_SpendArgsInline{k + 1}(frame, this_instr, {kept}))) {{")
                    self.emit("        ROP_MARK_DRAINED();")
                    self.emit("    }")
                    self.emit("}")
                    self.emit("else {")
                    self.emit(f"    if (Py_UNLIKELY(_PyRop_SpendArgsInline{k}(frame, this_instr, {kept}))) {{")
                    self.emit("        ROP_MARK_DRAINED();")
                    self.emit("    }")
                    self.emit("}")
                    return
        self.emit("switch (_PyIR_CallSlotOperands(ir_word)) {")
        self.emit("    case 0:")
        self.emit("        break;")
        for n in range(1, 4):
            self.emit(f"    case {n}:")
            self.emit(f"        if (Py_UNLIKELY(_PyRop_SpendArgsInline{n}(frame, this_instr, {kept}))) {{")
            self.emit("            ROP_MARK_DRAINED();")
            self.emit("        }")
            self.emit("        break;")
        locals4 = " | ".join(f"IR_F_LOCAL_{'ABCD'[k]}" for k in range(4))
        self.emit("    case 4:")
        self.emit(f"        if ((this_instr[1] & ({locals4})) != ({locals4})) {{")
        self.emit(f"            _PyRop_SpendArgs4(frame, this_instr, {kept});")
        self.emit("            ROP_MARK_DRAINED();")
        self.emit("        }")
        self.emit("        break;")
        self.emit("    default:")
        self.emit(f"        _PyRop_SpendArgs(frame, this_instr, {kept});")
        self.emit("        ROP_MARK_DRAINED();")
        self.emit("}")

    def emit_temporary(self, flag: str | None, line: str) -> None:
        """A statement for a home that is a temporary: a projection always
        is; an operand is unless the word marks it a local's"""
        if flag is None:
            self.emit(line)
            return
        self.emit(f"if (!(ir_word & {flag})) {{")
        self.emit(f"    {line}")
        self.emit("}")

    # Terminators

    def lower_term(self, block, label: str) -> None:
        t = block.term
        if isinstance(t, Goto):
            self.jump(t.target)
        elif isinstance(t, Branch):
            self.lower_branch(t)
        elif isinstance(t, CallTerm):
            self.lower_call(t)
        elif isinstance(t, Match):
            self.lower_switch(t)
        elif isinstance(t, Exit):
            self.lower_exit(t)

    def lower_switch(self, t: Match) -> None:
        """A chain of tests of one value against enum members
        (switch_chains): a C switch, which the compiler makes a jump table
        or a bit test where it pays"""
        self.emit(f"switch ({self.expr(t.subject)}) {{")
        for e in t.edges:
            if e.case == MATCH_OTHER:
                self.emit("    default:")
            else:
                self.emit(f"    case {self.expr(Name(e.case))}:")
            self.edge_jump(e, indent="        ", force=True)
        self.emit("}")

    def lower_branch(self, t: Branch) -> None:
        """The edge in the `if` is a cold one, under Py_UNLIKELY, when the
        other is not; else the edge that is not likely; the other edge
        follows, and falls through when its block is next"""
        cond = self.expr(t.cond)
        yes, no = t.if_true, t.if_false
        if is_cold_edge(yes) != is_cold_edge(no):
            taken, test = (yes, cond) if is_cold_edge(yes) else (no, negate(cond))
            test = f"Py_UNLIKELY({test})"
        elif yes.freq is Freq.likely:
            taken, test = no, negate(cond)
        else:
            taken, test = yes, cond
        other = no if taken is yes else yes
        self.emit(f"if ({test}) {{")
        self.log_case(taken, "    ")
        self.edge_jump(taken, indent="    ", force=True)
        self.emit("}")
        self.log_case(other)
        self.edge_jump(other)

    def edge_jump(self, e: Edge, payload: tuple[str, ...] = (), indent: str = "",
                  force: bool = False) -> None:
        """Go along an edge: a jump to its block, or the miss"""
        if e.target is None:
            self.emit(f"{indent}{self.miss()}")
            return
        self.jump(e.target, payload, indent, force)

    def jump(self, target: Target, payload: tuple[str, ...] = (), indent: str = "",
             force: bool = False) -> None:
        params = self.blocks[target.label].params
        values = list(payload) + [self.expr(a) for a in target.args]
        lays = self.program.layouts
        for k, (p, a) in enumerate(zip(params[len(payload):], target.args), len(payload)):
            # A pointer to a descendant layout passes as a pointer to the
            # ancestor the parameter names
            if isinstance(p.type, LayoutType) and self.type_of(a) != p.type:
                values[k] = f"(({c_type(p.type, lays)})({values[k]}))"
        pairs = [(p, v) for p, v in zip(params, values) if c_type(p.type, self.program.layouts) is not None]
        if len(pairs) > 1:
            temps = []
            for p, v in pairs:
                tmp = self.new_temp(c_type(p.type, self.program.layouts), "arg")
                self.emit(f"{indent}{tmp} = {v};")
                temps.append(tmp)
            pairs = [(p, tmp) for (p, _), tmp in zip(pairs, temps)]
        for p, v in pairs:
            if p.name != v:
                self.emit(f"{indent}{self.local(p.name)} = {v};")
        if force or target.label != self.next_label:
            self.emit(f"{indent}goto {self.label(target.label)};")

    def lower_call(self, t: CallTerm) -> None:
        x = self.program.externs.get(t.callee)
        if x is None or x.c is None:
            raise Unsupported(f"{self.arm.name}: {t.callee} has no C body (pending)")
        conv = CONVENTIONS[x.c.convention]
        args = self.c_args(t.args, x.params)
        cases = x.result.cases
        edges = {e.case: e for e in t.edges}
        if row_reads_pc(x):
            self.escape(row_sets_pc(x))
        if conv.transfer:
            # The callee leaves the word by the exit of the case it takes
            self.emit(f"{self.row_symbol(x)}({', '.join(args)});")
            return
        if conv.indexed:
            self.lower_indexed_call(t, x, args)
            return
        out = None
        for i, o in enumerate(conv.outcomes):
            if CSource.out in o.payload:
                out_type = cases[i].params[o.payload.index(CSource.out)].type
                out = self.new_temp(proto_type(out_type, self.program.layouts), "out")
                break
        if out is not None:
            args.append(f"&{out}")
        # A bool result is tested in place; any other is kept for the tests
        # and the payloads that read it
        inline = (conv.returns is CReturn.bool and len(conv.outcomes) == 2
                  and not drains(x))
        ret = scoped_call(x, f"{self.row_symbol(x)}({', '.join(args)})")
        if conv.returns is CReturn.void:
            # The row's one outcome always holds (raised)
            self.emit(f"{ret};")
            ret = ""
        elif not inline:
            call = ret
            ret = self.new_temp(RETURN_C[conv.returns], "ret")
            self.emit(f"{ret} = {call};")
        self.emit_post_call_drain(x)
        ways = []
        for i, outcome in enumerate(conv.outcomes):
            edge = edges[outcome.case or cases[i].name]
            payload = tuple(
                f"PyValue_Borrow({ret}.value)"
                if (src is CSource.value and p.type == HandleType(Handle.B))
                else source_text(src, ret, out)
                for src, p in zip(outcome.payload, cases[i].params))
            ways.append((outcome, edge, payload))
        # The way into the next block falls through; else the last way is
        # one that is not cold, and the cold ways take the tests
        ways.sort(key=lambda w: (self.falls_through(w[1]), not is_cold_edge(w[1])))
        cold = self.cold_ways([e for _, e, _ in ways])
        for outcome, edge, payload in ways[:-1]:
            test = test_text(outcome.test, conv.returns, ret)
            self.emit(f"if ({f'Py_UNLIKELY({test})' if edge in cold else test}) {{")
            self.log_case(edge, "    ")
            self.edge_jump(edge, payload, "    ", force=True)
            self.emit("}")
        _, edge, payload = ways[-1]
        self.log_case(edge)
        self.edge_jump(edge, payload)

    def log_case(self, e: Edge, indent: str = "") -> None:
        """The case-trail write of an extern's case edge, or of a branch on its
        payload's field (rop_record), which the observing evaluator alone
        expands"""
        k = self.trails.get((self.cur_label, e.case))
        if k is not None:
            self.emit(f"{indent}IR_LOG_CASE({k});")

    def falls_through(self, e: Edge) -> bool:
        return e.target is not None and e.target.label == self.next_label

    def cold_ways(self, edges: list[Edge]) -> list[Edge]:
        """The cold edges of a case test that has an edge that is not cold:
        their tests are unlikely"""
        cold = [e for e in edges if is_cold_edge(e)]
        return cold if len(cold) < len(edges) else []

    def lower_indexed_call(self, t: CallTerm, x: Extern, args: list[str]) -> None:
        """A row whose C result is the position of its case; a payload value
        is written through the last parameter (case_index), or is the second
        member of the result (case_payload)"""
        cases = x.result.cases
        payload_case = next((c for c in cases if c.params), None)
        conv = CONVENTIONS[x.c.convention]
        out = None
        if conv.returns is CReturn.case_payload:
            ret = self.new_temp(case_payload_c(x, self.program.layouts), "ret")
            index = f"{ret}.index"
            out = f"{ret}.payload"
        else:
            if payload_case is not None:
                out = self.new_temp(proto_type(payload_case.params[0].type, self.program.layouts),
                                    "out")
                args.append(f"&{out}")
            ret = self.new_temp("int", "ret")
            index = ret
        if row_reads_pc(x):
            self.escape(row_sets_pc(x))
        call = scoped_call(x, f"{self.row_symbol(x)}({', '.join(args)})")
        self.emit(f"{ret} = {call};")
        self.emit_post_call_drain(x)
        edges = {e.case: e for e in t.edges}
        ways = [(i, edges[c.name], (out,) if c.params else ()) for i, c in enumerate(cases)]
        ways.sort(key=lambda w: (self.falls_through(w[1]), not is_cold_edge(w[1])))
        cold = self.cold_ways([e for _, e, _ in ways])
        for i, edge, payload in ways[:-1]:
            test = f"{index} == {i}"
            self.emit(f"if ({f'Py_UNLIKELY({test})' if edge in cold else test}) {{")
            self.log_case(edge, "    ")
            self.edge_jump(edge, payload, "    ", force=True)
            self.emit("}")
        _, edge, payload = ways[-1]
        self.log_case(edge)
        self.edge_jump(edge, payload)

    def lower_exit(self, t: Exit) -> None:
        if t.kind in PC_EXITS:
            self.escape(True)
        if t.kind in ("next", "branch", "jump") and self.pending_closes:
            self.lower_tail_closes(t)
        elif t.kind == "next":
            self.emit("DISPATCH();")
        elif t.kind == "miss":
            self.emit(self.miss())
        elif t.kind == "redirect":
            self.emit("IR_REDIRECT();")
        elif t.kind in ("branch", "jump"):
            # The target is the family's operand: the word's static target.
            # A stub reports BRANCH and leaves the target to its caller.
            (target,) = t.args
            assert isinstance(target, Name)
            value = self.operand_value(target.name)
            self.emit(f"IR_BRANCH({value});")
        elif t.kind == "again":
            # The word runs again, under the handler it now names
            self.emit("next_instr = this_instr;")
            self.emit("DISPATCH_SAME_OPARG();")
        elif t.kind in ("raise", "unwind"):
            point = t.args[0]
            assert isinstance(point, Name)
            ingress = t.kind.upper()
            origin = ("frame->instr_ptr"
                      if self.program.points[point.name].pc is PcRole.left
                      else "this_instr")
            self.emit(f"PROCESS_ERROR_AT({ingress}, {self.points[point.name]}, {origin});")
        elif t.kind == "enter":
            # The links are frame.EnterLinks's, which the flat graph ran
            self.emit(f"ROP_ENTER({self.expr(t.args[0])});")
        elif t.kind == "yield":
            macro = "ROP_YIELD_FROM" if self.arm.family in DELEGATING_FAMILIES else "ROP_YIELD"
            self.emit(f"{macro}({self.expr(t.args[0])}, {self.resume_slot(t)});")
        elif t.kind == "return":
            caller, head = (self.expr(a) for a in t.args)
            self.emit(f"ROP_RETURN({caller}, {head});")
        elif t.kind == "exit":
            self.emit(f"IR_EXIT({self.expr(t.args[0])});")
        else:
            raise Unsupported(f"{self.arm.name}: {exit_label(t.kind)} is not lowered yet")

    def lower_tail_closes(self, t: Exit) -> None:
        """Rule LR 1: the closes before a dispatching exit leave the arm
        by a tail call.  Each close drops its count inline
        (ROP_TAIL_CLOSE); a value that would lose its last count keeps it
        and goes to a cold block, which parks it and the last count of every
        later close in the activation and leaves through the VM routine
        close_dispatch, which closes them in order and dispatches.  So the
        arm makes no call on any path to its exit, and finalizers run after
        its last decrement instead of between two.  The bindings
        (Python/ceval_macros.h) say what the macros do."""
        closes, self.pending_closes = self.pending_closes, []
        if len(closes) > TAIL_CLOSES:
            raise ValueError(f"{self.arm.name}: {len(closes)} tail closes, more "
                             f"than the activation parks ({TAIL_CLOSES})")
        tail = f"{self.prefix}_Tail{self.tails}"
        self.tails += 1
        for k, v in enumerate(closes):
            self.emit(f"ROP_TAIL_CLOSE({v}, {tail}_{k});")
        if t.kind == "next":
            self.emit("DISPATCH();")
            leave = "ROP_TAIL_DISPATCH();"
        else:
            (target,) = t.args
            assert isinstance(target, Name)
            value = self.operand_value(target.name)
            self.emit(f"IR_BRANCH({value});")
            leave = f"ROP_TAIL_BRANCH({value});"
        # Cold block k parks close k's value, then runs the later closes
        # in parking mode (Rest k + 1 onwards) and leaves
        n = len(closes)
        # A park leaves for close_dispatch, whose deallocations may read the
        # pc: each publishes it unless an escape point came before
        first = self.cur_label is not None and self.cur_label not in self.escaped
        for k, v in enumerate(closes):
            self.emit(f"{tail}_{k}:")
            if first:
                self.lines.append(PUBLISH_MARK + self.cur_label)
            self.emit(f"ROP_TAIL_PARK_FIRST({v});")
            if n > 1:
                self.emit(f"goto {tail}_Rest{k + 1};")
        for j in range(1, n + 1):
            if n > 1:
                self.emit(f"{tail}_Rest{j}:")
            self.emit(f"ROP_TAIL_PARK({closes[j]});" if j < n else leave)
        if first:
            self.escaped.add(self.cur_label)

    def resume_slot(self, t: Exit) -> str:
        """The home that the child's return value, or the value sent to a
        yielding generator, goes to: the resume point's definition"""
        assert t.resume is not None
        defs = self.program.points[t.resume].defs
        if not defs:
            raise Unsupported(f"{self.arm.name}: a resume point with no definition")
        (dst,) = defs
        return self.home_index(dst)


# The values that an arm's tail closes may park in the activation
# (_PyEvalActivation.tail_close, Include/internal/pycore_ceval.h)
TAIL_CLOSES = 8

# The families whose yield suspends in the delegating state
DELEGATING_FAMILIES = frozenset({"YieldFrom"})


def negate(text: str) -> str:
    """The C negation of a condition's text"""
    return f"!({text})"


@dataclass
class Decl:
    name: str
    ctype: str


def c_names(lines: list[str]) -> list[str]:
    """The identifiers in some lines of C"""
    return re.findall(r"\b[A-Za-z_]\w*\b", "\n".join(lines))


def block_uses_defs(lines: list[str]) -> tuple[set[str], set[str], dict[str, set[str]]]:
    """For a block's C: the names it reads before it sets them; the names
    it sets on every path through it (an assignment at its top level,
    before any label of its own); and for each label that a goto in a
    braced group leaves for, the names the group set before the goto (a
    jump's payload)"""
    uses: set[str] = set()
    defs: set[str] = set()
    edge: dict[str, set[str]] = {}
    group: list[str] = []
    depth = 0
    straight = True
    for line in lines[1:] if lines and lines[0].endswith(":") else lines:
        text = line.strip()
        if depth == 0 and text.endswith(":"):
            straight = False
        m = re.match(r"([A-Za-z_]\w*) = (.*);$", text)
        g = re.match(r"goto ([A-Za-z_]\w*);$", text)
        if m:
            uses |= {n for n in c_names([m.group(2)]) if n not in defs and n not in group}
            if depth == 0 and straight:
                defs.add(m.group(1))
            else:
                group.append(m.group(1))
        elif g:
            edge.setdefault(g.group(1), set()).update(group if depth else ())
        else:
            uses |= {n for n in c_names([text]) if n not in defs and n not in group}
        if text.endswith("{") or text == "}":
            group = []
        depth += text.count("{") - text.count("}")
    return uses, defs, edge


def live_in(head: str, region: set[str], succs: Mapping[str, list[str]],
            texts: Mapping[str, list[str]], label) -> set[str]:
    """The names that some path from head reads before it sets them"""
    ud = {lb: block_uses_defs(texts[lb]) for lb in region}
    live = {lb: set(ud[lb][0]) for lb in region}
    changed = True
    while changed:
        changed = False
        for lb in region:
            uses, defs, edge = ud[lb]
            out: set[str] = set()
            for s_ in succs[lb]:
                if s_ in region:
                    out |= live[s_] - edge.get(label(s_), set())
            new = uses | (out - defs)
            if new != live[lb]:
                live[lb] = new
                changed = True
    return live[head]


def cname(operand: str) -> str:
    """A C identifier part for an operand or a projection g.p"""
    return operand.replace(".", "_")


class MacroFunction(ArmLowerer):
    """A macro declared `c SYMBOL` as the C function that runtime C calls
    (the classifiers of Python/specialize.c): field, feedback and compare
    operations, branches and exits, with no operand homes or frame.  A
    `-> T` macro returns its result; a macro with cases hit(%r: T) and
    absent() returns whether it hit, with r in *out.  A binding macro
    (rop_bind), with cases value(%z: O) and refused(), is its adapter: it
    returns the case's index, value's word in *out, and calls the rows its
    body calls under their honesty scopes."""

    def __init__(self, program: Program, macro: Macro) -> None:
        super().__init__(program, macro, {}, {}, {}, outline_cold=False)
        self.prefix = "L"
        # The C type of the hit case's value, returned through *out
        self.hit: str | None = None
        # The adapter of a binding macro: value(%z) is case 0, refused() 1
        self.adapter = False

    def function(self) -> list[str]:
        m = self.arm
        assert isinstance(m, Macro) and m.c_symbol is not None
        lays = self.program.layouts
        readonly = Effect.writes not in m.contract.effect_set
        params = []
        for p in m.params:
            t = p.type
            if isinstance(t, SchemaType) and t.ctor is SchemaCtor.Fb:
                ctype = f"const {entry_struct(lays, t.schema)} *"
            elif t == HandleType(Handle.Name):
                ctype = "PyObject *"
            else:
                ctype = c_type(t, lays)
            if ctype is None:
                raise Unsupported(f"{m.name}: parameter {p.name} has no C type")
            params.append(f"{ctype}{'' if ctype.endswith('*') else ' '}{p.name}")
        if isinstance(m.result, Returns):
            ret = c_type(m.result.type, lays)
        elif [(k.name, len(k.params)) for k in m.result.cases] == [("value", 1),
                                                                    ("refused", 0)]:
            ret, self.adapter = "int", True
            params.append(f"{c_type(m.result.cases[0].params[0].type, lays)} *out")
        else:
            cases = {k.name: k.params for k in m.result.cases}
            if set(cases) != {"hit", "absent"} or len(cases["hit"]) != 1 or cases["absent"]:
                raise Unsupported(f"{m.name}: a C function has the cases hit(%r) and "
                                  "absent(), or value(%z) and refused()")
            ret, self.hit = "bool", c_type(cases["hit"][0].type, lays)
            params.append(f"{self.hit} *out")
        for label in self.info.order:
            b = self.blocks[label]
            self.lines.append(f"{self.label(label)}:")
            for p in b.params:
                ctype = c_type(p.type, lays)
                if isinstance(p.type, LayoutType) and readonly:
                    ctype = f"const {ctype}"
                self.declare(p.name, ctype)
                # A case's value that the block does not read
                self.emit(f"(void){p.name};")
            for st in b.stmts:
                if isinstance(st, Let) and st.name == DISCARD:
                    # A store or a row run for its effect
                    self.lower_let(st)
                    continue
                if not isinstance(st, Let):
                    raise Unsupported(f"{m.name}: {st} in a C function")
                ctype = c_type(st.type, lays)
                if isinstance(st.type, LayoutType) and readonly:
                    # A pointer into the const entry: the function only reads
                    ctype = f"const {ctype}"
                self.declare(self.local(st.name), ctype)
                self.emit(f"{st.name} = {self.expr(st.value, st.type)};")
            self.lower_term(b, label)
        return ([f"static inline {ret}", f"{m.c_symbol}({', '.join(params)})", "{"]
                + [f"    {d}" for d in self.decls]
                + [f"    {line}" for line in self.drop_unused_labels(self.lines)] + ["}"])

    def lower_call(self, t: CallTerm) -> None:
        if not self.adapter:
            raise Unsupported(f"{self.arm.name}: {t.callee} in a C function, which has no "
                              "frame")
        super().lower_call(t)

    def lower_exit(self, t: Exit) -> None:
        """A `-> T` macro returns its result; hit(%r) returns true with r in
        *out, absent() returns false; an adapter returns its case's index"""
        if self.adapter and t.kind == "value":
            self.emit(f"*out = {self.expr(t.args[0])};")
            self.emit("return 0;")
        elif self.adapter and t.kind == "refused":
            self.emit("return 1;")
        elif self.hit is None and t.kind == RESULT_CASE:
            self.emit(f"return {self.expr(t.args[0])};")
        elif self.hit is not None and t.kind == "hit":
            self.emit(f"*out = {self.expr(t.args[0])};")
            self.emit("return true;")
        elif self.hit is not None and t.kind == "absent":
            self.emit("return false;")
        else:
            raise Unsupported(f"{self.arm.name}: {t} in a C function")


def macro_functions(program: Program) -> list[str]:
    """The C function of each macro declared `c SYMBOL`, in declaration
    order"""
    out: list[str] = []
    for m in program.macros.values():
        if m.c_symbol is not None:
            out += MacroFunction(program, m).function() + [""]
    return out


def lower_arm(program: Program, arm: Arm, numbers: Mapping[str, int],
              points: Mapping[str, int], generic: Mapping[str, str | None],
              outline_cold: bool = True, build: Build = Build.gil) -> Lowering:
    return ArmLowerer(program, arm, numbers, points, generic, outline_cold, build).lower()


def has_build_bodies(program: Program, arm: Arm) -> bool:
    """Whether a use in the arm, directly or through the macros it expands,
    names a macro with a body for each build: the arm then lowers once per
    build (jit.md §3.7)"""
    seen: set[str] = set()
    work = [arm.graph]
    while work:
        for callee, _ in graph_calls(work.pop()):
            if callee in seen:
                continue
            seen.add(callee)
            if free_threaded_entry(callee) in program.macros:
                return True
            m = program.macros.get(callee)
            if m is not None and m.graph is not None:
                work.append(m.graph)
    return False

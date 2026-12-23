"""The path log's part of the generator (pyjit/design/jit.md §6.2).

The recorder (Python/trace_record.c) writes one entry per word.  Two parts
of an entry come from the arm's declarations, read here:

- the logged operands: the family operands that the arm reads and whose
  facts the verifier proves from the arm's tests (Program.facts), past those
  in force at entry.  The recorder logs each one's tag class, and for an
  object its type and version, and its shape where `obj.ShapeIs` holds.  A
  generic arm logs those of the candidates its adaptation admits, from which
  the compiler picks the candidate to expand (§6.3);
- the case trail: a call of an extern that does not adapt the word, with two
  or more cases that are neither cold nor raises, two of which reach a
  common arm exit, so that the edge to the next word does not tell them
  apart.  A `cf.Branch` on a field of an extern's case payload (a recipe
  that the extern found at run time, `poly_method`'s) is one too, when its
  edges are of that kind: the trace cannot know the field when it
  compiles.  Each such edge writes `IR_LOG_CASE(k)`, `k` numbered per arm
  in block order.

The trace compiler reads the same numbering to settle the extern's case.
"""

from collections.abc import Mapping
from dataclasses import dataclass, fields, is_dataclass

from rop_catalog import READ_ONLY_EFFECTS, AccessMode, Effect, FieldKind, Handle, Wrap
from rop_bind import BOUND_OPS
from rop_check import CANDIDATE, Program, arm_elements, group_parts
from rop_expand import Origin, flatten
from rop_facts import SHAPE_IS
from rop_model import (makes_call, ADAPTS_COUNTER, Arm, Block, Branch, CallTerm, Cases, Edge, EnumType, Exit, Freq, Goto, Guard,
                       HandleType, Let, Name, ScalarType, WrapType, flat_stmts, reachable,
                       successors, term_edges)

# The most operands an entry logs (_PyTrace_FACTS in pycore_trace.h)
LOG_OPERANDS = 2

# The position of element k of a call's argument list (`args: [a0: Src]`)
# is CALL_ELEMENT + k: the recorder reads its home from the call word
# (_PyIR_CallOperand), past the self slot when the word has one.  The self
# slot is element -1, at CALL_SELF.
CALL_SELF = 0x80
CALL_ELEMENT = CALL_SELF + 1

# The alias class of a call feedback entry's fields (`writes(CallEntry.*)`)
CALL_ENTRY = "CallEntry."

# The rows whose result is a view of their first operand: a fact of the view
# is a fact of the operand
VIEWS = frozenset({"val.AsObject", "obj.As"})


class RecordError(Exception):
    pass


@dataclass(frozen=True, slots=True)
class LoggedOperand:
    operand: str
    position: int       # in the family's placements
    offset: int         # bit offset in the image of the head and operand words
    bits: int
    shape: bool         # the arm guards the operand's shape


def read_operand(param_type: object) -> bool:
    """Whether an operand of this type is a home that the arm reads: not a
    destination or an Out group"""
    if isinstance(param_type, WrapType):
        if param_type.wrap is Wrap.Out:
            return False
        param_type = param_type.arg
    return isinstance(param_type, HandleType) and param_type.handle is not Handle.Dst


def is_adaptation(macro) -> str | None:
    """The case an adaptation macro leaves by when it changes nothing, its
    declared `adapts(quiet: case)`, which the checker holds to the body.
    Adaptation is never compiled (jit.md §6.3)."""
    if macro is None or macro.contract.adapts in (None, ADAPTS_COUNTER):
        return None
    return macro.contract.adapts


def candidates(program: Program, arm: Arm) -> list[str]:
    """The arms a generic arm's adaptation admits, in its order
    (`fb.Candidate` in block order of the adaptation macro's body)"""
    fam = program.families[arm.family]
    if fam.generic is None or arm.name != f"{arm.family}.{fam.generic}":
        return []
    out: list[str] = []
    for b in arm.graph.blocks:
        t = b.term
        macro = program.macros.get(t.callee) if isinstance(t, CallTerm) else None
        if macro is None or is_adaptation(macro) is None:
            continue
        for mb in macro.graph.blocks:
            for st in mb.stmts:
                if (isinstance(st, Let) and st.value.callee == CANDIDATE
                        and isinstance(st.value.args[0], Name)):
                    name = st.value.args[0].name.removeprefix("py.")
                    if name not in out:
                        out.append(name)
    return out


def candidate_arms(program: Program, generic: Arm, names=None) -> list[str]:
    """The member arms of each candidate for a generic word: every arm that
    the candidate's name stands for (its `over` members and slot classes),
    of names if given"""
    out = []
    decides = adaptation_immediates(program, generic)
    for c in candidates(program, generic):
        for name in program.arms:
            if names is not None and name not in names:
                continue
            # A candidate of another family stands in for the word only when
            # that family declares the same operands, so that the word's
            # encoding is its own (AppendText.Generic installs Binary's arms)
            if same_operands(program, program.arms[name].family, generic.family) and (
                    name == c or name.startswith(c + "_")):
                check_candidate(program, generic, program.arms[name], decides)
                out.append(name)
    return out


@dataclass(frozen=True, slots=True)
class LoggedCallee:
    """A generic call arm's inlining of the callee the log entered: the C
    function of the classifier row, and for each case the log compiler
    inlines, the case's number in the row's `cases(...)` and the candidate
    arm whose template it expands"""
    generic: str
    classify: str
    cases: tuple[tuple[int, str], ...]


def adaptation_candidates(program: Program, generic: Arm) -> dict[str, str]:
    """The candidate arm that each case of the generic arm's adaptation
    installs, by case name (the edge into a block that makes the candidate)"""
    out: dict[str, str] = {}
    for b in generic.graph.blocks:
        t = b.term
        macro = program.macros.get(t.callee) if isinstance(t, CallTerm) else None
        if macro is None or is_adaptation(macro) is None:
            continue
        blocks = {mb.label: mb for mb in macro.graph.blocks}
        for mb in macro.graph.blocks:
            if not isinstance(mb.term, CallTerm):
                continue
            for e in mb.term.edges:
                target = blocks.get(e.target.label) if e.target is not None else None
                for st in (target.stmts if target is not None else ()):
                    if (isinstance(st, Let) and st.value.callee == CANDIDATE
                            and isinstance(st.value.args[0], Name)):
                        out.setdefault(e.case, st.value.args[0].name.removeprefix("py."))
    return out


def logged_callees(program: Program, arm: Arm) -> LoggedCallee | None:
    """The declaration `inlines(row: case -> py.Arm, ...)` of a generic call
    arm, checked: the row is read-only (the recorder runs it before the word,
    so it must not adapt, write feedback, allocate or run Python), every case
    is a case of the row and of the adaptation's own classification, and its
    arm is the candidate that case installs and declares `inlines`"""
    d = arm.logged
    if d is None:
        return None
    if not candidates(program, arm):
        raise RecordError(f"{arm.name}: inlines(...) belongs to a generic arm with an adaptation")
    row = program.externs.get(d.classifier)
    if row is None or not isinstance(row.result, Cases) or row.c is None:
        raise RecordError(f"{arm.name}: {d.classifier} is not a classifier row with cases and a C body")
    # The recorder runs the row before the word, on its own scratch entry:
    # it may read, and write the entry it is given (the call entry's fields),
    # and nothing else
    for e in row.contract.effects:
        entry_write = e.effect is Effect.writes and e.fields and all(
            f.startswith(CALL_ENTRY) for f in e.fields)
        if e.effect not in READ_ONLY_EFFECTS and not entry_write:
            raise RecordError(f"{arm.name}: {d.classifier} declares {e.effect.value}; the "
                              f"recorder runs it before the word, so it may only read and "
                              f"fill the entry it is given (writes({CALL_ENTRY}*))")
    index = {c.name: i for i, c in enumerate(row.result.cases)}
    installs = adaptation_candidates(program, arm)
    out = []
    for case, name in d.cases:
        if case not in index:
            raise RecordError(f"{arm.name}: {d.classifier} has no case {case}")
        if installs.get(case) != name:
            raise RecordError(f"{arm.name}: the adaptation installs {installs.get(case)} for "
                              f"{case}, not {name}")
        target = program.arms.get(name)
        if target is None or not target.inlines:
            raise RecordError(f"{arm.name}: {name} does not declare inlines")
        out.append((index[case], name))
    return LoggedCallee(arm.name, row.c.symbol, tuple(out))


def adaptation_immediates(program: Program, generic: Arm) -> set[str]:
    """The word's immediates (its enum and scalar operands) that the generic
    arm's adaptation takes: it chooses a candidate by them as well as by the
    operands' values"""
    params = {p.name for p in program.families[generic.family].params
              if isinstance(p.type, (EnumType, ScalarType))}
    out: set[str] = set()
    for b in generic.graph.blocks:
        t = b.term
        if isinstance(t, CallTerm) and is_adaptation(program.macros.get(t.callee)) is not None:
            out |= {a.name for a in t.args if isinstance(a, Name) and a.name in params}
    return out


def member_operand(program: Program, arm: Arm) -> str | None:
    """The operand that arm's `over` member fixes, or None"""
    if arm.member is None:
        return None
    for ms in program.member_sets.values():
        base = ms.arms.get(arm.member)
        if base is not None and (arm.name == base or arm.name.startswith(base + "_")):
            return ms.operand
    return None


def names_operand(node: object, name: str) -> bool:
    if isinstance(node, Name):
        return node.name == name
    if isinstance(node, (tuple, list)):
        return any(names_operand(x, name) for x in node)
    if is_dataclass(node) and not isinstance(node, type):
        return any(names_operand(getattr(node, f.name), name) for f in fields(node))
    return False


def check_candidate(program: Program, generic: Arm, arm: Arm, decides: set[str]) -> None:
    """The trace compiler expands a candidate in place of a generic word
    when the word's member and the logged facts admit it (jit.md §6.3), so
    a candidate must be right for every value of an immediate that the
    adaptation chooses by: it fixes the immediate by its member (`over`), or
    reads it.  A candidate that reads feedback is admitted only through the
    entry its installer wrote, never in a trace (trace_reduce.c admits)."""
    if arm.contract.feedback:
        return
    for op in sorted(decides):
        if member_operand(program, arm) != op and not names_operand(arm.graph, op):
            raise RecordError(
                f"{arm.name}: a candidate of {generic.name}, whose adaptation chooses by "
                f"{op}, neither fixes {op} (over) nor reads it")


def same_operands(program: Program, a: str, b: str) -> bool:
    """Whether families a and b declare the same operands, which fix the
    same word encoding"""
    pa, pb = program.families[a].params, program.families[b].params
    return a == b or [(p.name, str(p.type)) for p in pa] == [(p.name, str(p.type)) for p in pb]


def bound_operands(program: Program, arm: Arm) -> tuple[LoggedOperand, ...]:
    """The arguments of a bound arm's call.Bound<n> (rop_bind): the
    binding's body tests them in the binding's template, which the log
    compiler expands in the arm's place"""
    calls = [b.term for b in arm.graph.blocks
             if isinstance(b.term, CallTerm) and b.term.callee in BOUND_OPS.values()]
    if not calls:
        return ()
    operand_of = operand_roots(arm)
    elements = arm_elements(arm)
    out = []
    for a in calls[0].args[1:]:
        e = elements.get(operand_of(a.name)) if isinstance(a, Name) else None
        if e is None:
            raise RecordError(f"{arm.name}: a bound call's argument {a} is not an element "
                              "of the call's argument list")
        out.append(LoggedOperand(operand_of(a.name), CALL_ELEMENT + e.index, 0, 0, False))
    return tuple(out)


def logged_operands(program: Program, arm: Arm) -> tuple[LoggedOperand, ...]:
    """The operands whose facts the recorder logs for arm, in operand order.
    A bound arm logs its call's arguments: its own tests are of the callable,
    which its guards check."""
    bound = bound_operands(program, arm)
    members = candidate_arms(program, arm)
    if bound:
        out = bound
    elif members:
        union: dict[int, LoggedOperand] = {}
        for name in members:
            for o in tested_operands(program, program.arms[name]):
                old = union.get(o.position)
                union[o.position] = o if old is None or o.shape else old
        out = tuple(union[k] for k in sorted(union))
    else:
        out = tested_operands(program, arm)
    if len(out) > LOG_OPERANDS:
        raise RecordError(f"{arm.name} logs {len(out)} operands; an entry holds "
                          f"{LOG_OPERANDS} (_PyTrace_FACTS)")
    # Every other home the arm reads, while the entry has room: its tag is
    # the kind the log compiler guards where the loop first reads the home
    logged = {o.position for o in out}
    rest = [o for o in read_operands(program, arm) if o.position not in logged]
    out = tuple(sorted((*out, *rest[:LOG_OPERANDS - len(out)]), key=lambda o: o.position))
    return out


def read_operands(program: Program, arm: Arm) -> tuple[LoggedOperand, ...]:
    """The home operands that arm reads, in operand order"""
    placements = program.encodings[arm.family].placements
    params = {p.name: p for p in program.families[arm.family].params}
    return tuple(LoggedOperand(pl.operand, i, pl.slots[0].offset + pl.shift, pl.bits, False)
                 for i, pl in enumerate(placements)
                 if pl.kind is FieldKind.home and pl.slots and pl.operand in params
                 and read_operand(params[pl.operand].type))


def operand_roots(arm: Arm):
    """A function from a name of arm's graph to the family operand it is a
    use (or a view of a use) of, or to the name itself"""
    root: dict[str, str] = {}
    for b in arm.graph.blocks:
        for st in flat_stmts(b.stmts):
            if not isinstance(st, Let) or not st.value.args:
                continue
            first = st.value.args[0]
            if isinstance(first, Name) and (st.value.callee == "frame.Use"
                                            or st.value.callee in VIEWS):
                root[st.name] = first.name

    def operand_of(name: str) -> str:
        seen = set()
        while name in root and name not in seen:
            seen.add(name)
            name = root[name]
        return name.partition(".")[0]
    return operand_of


def tested_operands(program: Program, arm: Arm) -> tuple[LoggedOperand, ...]:
    """The operands of arm that its tests prove facts of"""
    placements = program.encodings[arm.family].placements
    homes = {pl.operand: (i, pl) for i, pl in enumerate(placements)
             if pl.kind is FieldKind.home and pl.slots}
    params = {p.name: p for p in program.families[arm.family].params}
    operand_of = operand_roots(arm)
    graph_facts = program.facts.get(arm.name)
    if graph_facts is None:
        return ()
    entry = graph_facts.at((arm.graph.blocks[0].label, (0,))).facts
    tested: dict[str, set[str]] = {}
    for pf in graph_facts.points.values():
        for f in pf.facts - entry:
            for s in f.subjects:
                op = operand_of(pf.canonical(s))
                if op in homes and read_operand(params[op].type):
                    tested.setdefault(op, set()).add(f.fact)
    out = []
    for op in sorted(tested, key=lambda o: homes[o][0]):
        i, pl = homes[op]
        out.append(LoggedOperand(op, i, pl.slots[0].offset + pl.shift, pl.bits,
                                 SHAPE_IS in tested[op]))
    return tuple(out)


def admission_facts(program: Program, arm: Arm) -> tuple[tuple[str, object, int], ...]:
    """The facts of one operand each that arm's entry block proves by its
    last guard, past those in force at entry, each (fact, its type
    argument, the operand's position in the family's placements): what the
    word's operands must satisfy for the arm to go on past its guards, so
    that the log compiler admits a candidate of a generic word by the
    logged facts (§6.3).  They come from the declared tests of the rows
    and macros the guards call (Program.facts).  They are read right after
    the last guard: a release later in the block may run Python, which
    kills a fact of the heap (a versioned fact of the type)."""
    graph_facts = program.facts.get(arm.name)
    if graph_facts is None:
        return ()
    placements = program.encodings[arm.family].placements
    homes = {pl.operand: i for i, pl in enumerate(placements)
             if pl.kind is FieldKind.home and pl.slots}
    params = {p.name: p for p in program.families[arm.family].params}
    operand_of = operand_roots(arm)
    first = arm.graph.blocks[0].label
    entry = graph_facts.at((first, (0,))).facts
    last = max((p for p in graph_facts.points if p[0] == first), default=None)
    if last is None:
        return ()
    guards = [i for i, st in enumerate(arm.graph.blocks[0].stmts) if isinstance(st, Guard)]
    after = (first, (guards[-1] + 1,)) if guards else None
    pf = graph_facts.at(after if after in graph_facts.points else last)
    out = set()
    for f in pf.facts - entry:
        if len(f.subjects) != 1:
            continue
        subject = pf.canonical(f.subjects[0])
        op = operand_of(subject)
        # The log has facts of a group's first home only: a fact of a later
        # part (the cursor the receiver's type implies, INDEXED_RECEIVERS)
        # is not one the log can show
        group, _, part = subject.partition(".")
        if part and op == group and op in params and \
                part != (group_parts(params[op].type) or (part,))[0]:
            continue
        if op in homes and read_operand(params[op].type):
            out.add((f.fact, f.type_arg, homes[op]))
    return tuple(sorted(out, key=lambda x: (x[2], x[0], str(x[1]))))


def raise_case(program: Program, callee: str, case: str) -> bool:
    x = program.externs[callee]
    if not isinstance(x.result, Cases):
        return False
    for c in x.result.cases:
        if c.name == case:
            return any(isinstance(p.type, HandleType) and p.type.handle is Handle.Err
                       for p in c.params)
    return False


def is_extern_call(program: Program, t: object) -> bool:
    """A call of an extern that is not adaptation: an extern that writes
    the word's feedback adapts it, and adaptation is never compiled into a
    trace (jit.md §6.3)"""
    if not isinstance(t, CallTerm):
        return False
    x = program.externs.get(t.callee)
    return (x is not None and makes_call(x)
            and not any(a.mode is AccessMode.write for a in x.contract.feedback))


def exits_from(blocks: Mapping[str, Block], label: str) -> set[tuple]:
    """The arm exits reachable from a block: kind and operands, or a miss"""
    out: set[tuple] = set()
    for lab in reachable([label], lambda b: successors(blocks[b].term)):
        t = blocks[lab].term
        if isinstance(t, Exit):
            out.add((t.kind, tuple(str(a) for a in t.args)))
        out.update(("miss",) for e in term_edges(t) if e.miss)
    return out


def payload_params(program: Program, blocks: Mapping[str, Block],
                   order: tuple[str, ...]) -> set[str]:
    """The block parameters bound to an extern call's case payload"""
    out: set[str] = set()
    for label in order:
        t = blocks[label].term
        if not is_extern_call(program, t):
            continue
        result = program.externs[t.callee].result
        cases = {c.name: c for c in result.cases} if isinstance(result, Cases) else {}
        for e in t.edges:
            if e.target is not None and e.case in cases:
                params = blocks[e.target.label].params
                out.update(p.name for p in params[:len(cases[e.case].params)])
    return out


def payload_field(block: Block, t: Branch, payloads: set[str],
                  kind_conds: set[str]) -> bool:
    """Whether a branch tests a field of an extern's payload, loaded in its block,
    or a dict's dynamic DictKeys.kind layout (unicode vs general entries)."""
    if not isinstance(t.cond, Name):
        return False
    if t.cond.name in kind_conds:
        return True
    for st in block.stmts:
        if isinstance(st, Let) and st.name == t.cond.name:
            v = st.value
            return (v.callee == "fb.Load" and isinstance(v.args[0], Name)
                    and v.args[0].name in payloads)
    return False


def dict_keys_kind_conds(blocks: Mapping[str, Block],
                         order: tuple[str, ...]) -> set[str]:
    """SSA names derived from dynamic heap layout/memory reads
    (DictKeys.kind or raw mem.Load*), tracked across macro-inlining Goto
    block parameters so cf.Branch on them receives case trails."""
    derived: set[str] = set()
    for label in order:
        b = blocks[label]
        for st in b.stmts:
            if isinstance(st, Let):
                v = st.value
                if ((v.callee == "obj.LoadField" and len(v.args) >= 2 and
                        getattr(v.args[1], "path", None) == "DictKeys.kind")
                        or v.callee in ("mem.Load8", "mem.Load16", "mem.Load32", "mem.Load64",
                                        "val.IsUncounted")):
                    derived.add(st.name)
                elif any(isinstance(a, Name) and a.name in derived for a in v.args):
                    derived.add(st.name)
        if isinstance(b.term, Goto):
            tgt = b.term.target
            params = blocks[tgt.label].params
            for a, p in zip(tgt.args, params):
                if isinstance(a, Name) and a.name in derived:
                    derived.add(p.name)
    return derived


def trail_edges(program: Program, blocks: Mapping[str, Block],
                order: tuple[str, ...],
                origin: Mapping[str, Origin]) -> dict[tuple[str, str], int]:
    """The case-trail number of each edge (block label, case) of the flat
    graph that writes IR_LOG_CASE.  An adaptation's edges write none: no
    template compiles it (jit.md §6.3), and the log compiler reads the
    trail in order, so a recording that samples would misread the word's
    later cases."""
    out: dict[tuple[str, str], int] = {}
    payloads = payload_params(program, blocks, order)
    kind_conds = dict_keys_kind_conds(blocks, order)
    for label in order:
        o = origin.get(label)
        if o is not None and any(is_adaptation(program.macros.get(name)) is not None
                                 for name, _ in o.chain):
            continue
        t = blocks[label].term
        if isinstance(t, Branch) and payload_field(blocks[label], t, payloads, kind_conds):
            live = [e for e in (t.if_true, t.if_false) if e.freq is not Freq.cold and not e.miss]
        elif is_extern_call(program, t):
            live = [e for e in t.edges
                    if e.freq is not Freq.cold and not e.miss
                    and not raise_case(program, t.callee, e.case)]
        else:
            continue
        if len(live) < 2:
            continue
        reach = [exits_from(blocks, e.target.label) for e in live]
        if not any(reach[i] & reach[j] for i in range(len(reach))
                   for j in range(i + 1, len(reach))):
            continue
        for e in live:
            out[(label, e.case)] = len(out)
    if len(out) > 255:
        raise RecordError("more than 255 case-trail edges in one arm")
    return out


def arm_trail_edges(program: Program, arm: Arm) -> dict[tuple[str, str], int]:
    info = flatten(program, arm)
    return trail_edges(program, info.blocks, info.order, info.origin)

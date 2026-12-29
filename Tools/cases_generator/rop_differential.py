"""The differential test of the reference evaluator against the build.

For an arm and an input state, the interpreter's own arm runs in the build
(`_testinternalcapi.rop_run`, on a private copy of a template code's words,
the JIT off: no compiled unit exists for the copy) and the evaluator runs the
arm's graph (rop_eval.Interpreter).  Both end in a `Result`, compared field
by field:

- the exit taken (`next`, `branch`, `raise`); a miss runs the family's
  generic arm on the same word in the build, so after a miss the evaluator
  runs the generic arm too;
- the word of every home the arm's family names, with object words mapped to
  the state's names for them;
- the pending exception, by type and message;
- the reference count and the contents of every object of the state.

A state is a `Case`: a recipe, not memory, so it is built once for the build
and once for the evaluator.  The build's words end in sentinel words that
return a marker, so the exit is the marker that comes back; a home is read by
a run whose sentinels return it.
"""

from __future__ import annotations

import ctypes
import gc
import faulthandler
import os
import pickle
import random
import re
import signal
import types
from collections.abc import Callable
from dataclasses import dataclass, field

import rop_eval
import rop_expand
from rop_catalog import FieldKind, Handle, SchemaCtor, Slot, TestKind, Wrap
from rop_check import Program, fixed_locals, group_parts, is_args, is_out, locals_operands
from rop_eval import (CLeaves, Context, Interpreter, NotModelled, Precondition, Outcome, WordState, bits_f64,
                      f64_bits, s64, u64)
from rop_model import SELF_ELEMENT, EnumType, Exit, HandleType, ScalarType, SchemaType, WrapType

# The names that the template's code holds in co_names, for the name operands: attributes of the
# pool's objects (`Holder.a`), a method of a list, a builtin and names that nothing has
NAME_USES = ("a1.a", "a1.b", "a1.k", "a1.append", "a1.missing", "a1.__class__", "len", "a1.real")
# and its constants, which `Const.Pool` indexes: the compiler keeps the index in range
CONST_USES = ("a2 = 'text'", "a3 = 2.5", "a4 = (1, 'x')", "a5 = 123456789012345678901234567890")
# The template: a function with locals and, held by its nested calls, temporaries
LOCALS = 12
TEMPLATE_SOURCE = (
    "def template(%s):\n" % ",".join(f"a{i}" for i in range(LOCALS))
    + "".join(f"    a{i % LOCALS} = a{(i + 1) % LOCALS} + a{(i + 2) % LOCALS}\n" for i in range(30))
    + "    if a0 is g:\n"
    + "".join(f"        {n}\n" for n in NAME_USES + CONST_USES)
    + "    return f(" + ",".join(f"g(a{i % LOCALS})" for i in range(24)) + ")\n"
)
# Locals reserved for the markers that the sentinel words return
MARKERS = 2
STATE_LOCALS = LOCALS - MARKERS
STATE_TEMPS = 20
# The feedback entry's field: IR_FB_SHARED, the header that a site with no entry of its
# own shares.  It never triggers specialisation and nothing but its header is written.
FB_FIELD = 4095
# The field of an entry of the site's own, which the case lays out (Case.fb)
FB_OWN = 0

dealloc_api = ctypes.pythonapi._Py_Dealloc
dealloc_api.argtypes = [ctypes.c_void_p]
decref = ctypes.pythonapi.Py_DecRef
decref.argtypes = [ctypes.c_void_p]
incref = ctypes.pythonapi.Py_IncRef
incref.argtypes = [ctypes.c_void_p]


def refcount(obj_id: int) -> int:
    return ctypes.c_uint32.from_address(obj_id).value


def dealloc(obj_id: int) -> None:
    dealloc_api(obj_id)


# Words in the state

class Holder:
    "An instance with attributes"
    def __init__(self) -> None:
        self.a = 1
        self.b = "two"


# Objects a home may hold, each built fresh for each copy of a state
OBJECTS: dict[str, Callable[[], object]] = {
    "list": lambda: [1, 2, 3],
    "empty_list": lambda: [],
    "tuple": lambda: (4, "five", 6.5),
    "str": lambda: "ab" + "c",
    "dict": lambda: {"k": 1},
    "bigint": lambda: 2**70,
    "nan": lambda: float("nan"),
    "object": object,
    "holder": Holder,
    "cell": lambda: types.CellType(1),
    "empty_cell": types.CellType,
    "range": lambda: range(3),
    "iter": lambda: iter([1, 2, 3]),
    "len": lambda: len,
    "isinstance": lambda: isinstance,
    "append": lambda: [].append,
    "type": lambda: type,
    "strcls": lambda: str,
    "tuplecls": lambda: tuple,
    "pyfunc": lambda: PYFUNC,
    "empty_tuple": lambda: (),
    "code": lambda: compile("a", "<pool>", "eval"),
    "exception": lambda: ValueError("pool"),
    "stop": lambda: StopIteration(1),
}
PYFUNC = eval("lambda a=0: a")
# Words a home may hold: ("int", n), ("float", d), ("none",), ("true",), ("false",),
# ("null",), ("obj", key)
POOL: list[tuple] = [
    ("int", 0), ("int", 1), ("int", -1), ("int", 7), ("int", 2**49), ("int", -2**50),
    ("float", 0.5), ("float", -2.0), ("float", 1e300), ("float", float("inf")),
    ("none",), ("true",), ("false",),
    ("obj", "list"), ("obj", "empty_list"), ("obj", "tuple"), ("obj", "str"), ("obj", "dict"),
    ("obj", "bigint"), ("obj", "nan"), ("obj", "object"), ("obj", "holder"),
]
# What a call's callable may be: the callables that the call arms specialise on
CALLEES: list[tuple] = [("obj", k) for k in ("len", "isinstance", "append", "type", "strcls",
                                              "tuplecls", "pyfunc", "object", "holder", "list")]
NUMBERS: list[tuple] = [p for p in POOL if p[0] in ("int", "float")] + [
    ("obj", "bigint"), ("obj", "nan")]


@dataclass(frozen=True)
class Home:
    "One home operand of a case: its slot, class and the word it starts with"
    slot: int
    local: bool
    spec: tuple


@dataclass(frozen=True)
class Case:
    arm: str
    homes: tuple[tuple[str, Home], ...]
    imms: tuple[tuple[str, object], ...] = ()
    # The bytes of the site's own feedback entry that the family's fb operand
    # names; None is the shared header (Harness.header), an entry of no site
    fb: bytes | None = None

    # The element homes of each span operand, in order
    vecs: tuple[tuple[str, tuple[Home, ...]], ...] = ()

    def home(self, operand: str) -> Home:
        return dict(self.homes)[operand]

    def all_homes(self) -> list[tuple[str, Home]]:
        "Every home of the case with a label: an operand's name, or `operand[i]` for a span's element"
        return [*self.homes, *((f"{op}[{i}]", h) for op, els in self.vecs for i, h in enumerate(els))]


@dataclass
class Result:
    exit: str
    homes: dict[str, object] = field(default_factory=dict)
    exc: tuple[str, str] | None = None
    refs: dict[str, int] = field(default_factory=dict)
    contents: dict[str, str] = field(default_factory=dict)
    unverified: str = ""
    # The arm's own guards failed: the word went on in the family's generic arm
    missed: bool = False


class Uncovered(Exception):
    "The arm or the input is outside what the differential covers; the message says why"


class Harness:
    def __init__(self, capi, program: Program) -> None:
        self.capi, self.program = capi, program
        self.build = rop_eval.Build.from_c(capi)
        self.cx = Context(self.build)
        self.leaves = CLeaves(capi)
        self.handlers = capi.rop_arms()
        ns: dict = {}
        exec(TEMPLATE_SOURCE, ns)
        self.template = ns["template"]
        (self.nlocalsplus, self.nfixed, self.nslots, self.const_first, self.nconst) = \
            capi.rop_shape(self.template)
        self.names = self.template.__code__.co_names
        # The versions of the types that the pool's objects have, which the entries record
        version_at = self.cx.off("Type.version")
        self.versions = sorted({ctypes.c_uint32.from_address(id(type(o)) + version_at).value
                                for o in (None, True, 1, 1.5, "s", (), [], {}, object(), Holder())})
        assert self.nlocalsplus == LOCALS and self.nslots - self.nfixed >= STATE_TEMPS
        self.tag = self.cx.k("Py_TAG_REFCNT")
        # The header that sites without an entry of their own share: its
        # counter is unreachable and never triggers (_PyIR_FbOfHandler asserts it)
        header = bytearray(8)
        at = self.cx.off("FbHeader.counter")
        header[at:at + 2] = self.cx.k("UNREACHABLE_BACKOFF").to_bytes(2, "little")
        self.header = bytes(header)

    # Words

    def int_word(self, n: int) -> int:
        shift = self.cx.k("Py_INT_SHIFT")
        return rop_eval.MODELS["val.FromIntScaled"](self.cx, n << shift)

    def float_word(self, d: float) -> int:
        return u64(f64_bits(d) + self.cx.k("Py_DOUBLE_OFFSET"))

    def object_word(self, obj) -> int:
        refs = refcount(id(obj))
        return id(obj) | (self.tag if refs >= 1 << 31 else 0)

    def materialize(self, case: Case):
        """The state of a case, new: its words by slot, and the objects by name.
        Each object word holds one reference of its own."""
        objs: dict[str, object] = {}
        words: dict[int, int] = {}
        for operand, home in case.all_homes():
            kind = home.spec[0]
            if kind == "null":
                w = 0
            elif kind == "int":
                w = self.int_word(home.spec[1])
            elif kind == "float":
                w = self.float_word(home.spec[1])
            elif kind == "index":
                w = self.cx.k("Py_INDEX_BASE") + home.spec[1]
            else:
                obj = {"none": None, "true": True, "false": False}[kind] \
                    if kind != "obj" else objs.setdefault(home.spec[1], OBJECTS[home.spec[1]]())
                w = self.object_word(obj)
                if not w & self.tag:
                    incref(id(obj))
                if kind != "obj":
                    objs.setdefault(kind, obj)
            words[home.slot] = w
        return objs, words

    def normalize(self, w: int, names: dict[int, str]):
        "A word as a value that compares across copies of a state"
        cx = self.cx
        if w == 0:
            return ("null",)
        if rop_eval.is_inline_int(cx, w):
            return ("int", rop_eval.inline_int64(cx, w))
        if rop_eval.is_inline_float(cx, w):
            d = rop_eval.inline_float(cx, w)
            return ("float", repr(d))
        if rop_eval.is_tagged_index(cx, w):
            return ("index", w - cx.k("Py_INDEX_BASE"))
        obj_id = rop_eval.object_of(cx, w)
        if obj_id in names:
            return ("obj", names[obj_id])
        obj = ctypes.cast(obj_id, ctypes.py_object).value
        return ("new", type(obj).__name__, ADDRESS.sub("0x", safe_repr(obj)))

    # The word

    def encode(self, case: Case) -> list[int]:
        "The head and payload words of the case's arm"
        program = self.program
        arm = program.arms[case.arm]
        family = arm.name.split(".")[0]
        enc = program.encodings[family]
        fam = program.families[family]
        fixed = fixed_locals(program, arm)
        bits = 0
        flags = 0
        values = dict(case.imms)
        types = {p.name: p.type for p in fam.params}
        for pl in enc.placements:
            if pl.kind is FieldKind.home:
                parts = group_parts(types[pl.operand])
                home = case.home(f"{pl.operand}.{parts[0]}" if parts else pl.operand)
                v = home.slot
                slot = pl.slots[0]
                if slot.word == 0 and home.local:
                    flags |= {Slot.A: 1 << 9, Slot.B: 1 << 10, Slot.C: 1 << 11,
                              Slot.D: 1 << 12}[slot]
            elif pl.kind in (FieldKind.target, FieldKind.name):
                v = values[pl.operand] & ((1 << pl.bits) - 1)
            elif pl.kind is FieldKind.feedback:
                v = self.fb_field(case)
            elif pl.kind is FieldKind.imm:
                v = values[pl.operand]
                if isinstance(v, str):
                    v = self.cx.enum(types[pl.operand].name, v)
                v = int(v)
            elif pl.kind is FieldKind.vector:
                v = len(dict(case.vecs)[pl.operand])
            elif pl.kind is FieldKind.flag:
                # A flag of the head: the enum's second member sets its bit
                members = self.program.enums[types[pl.operand].name].members
                flags |= list(members).index(values[pl.operand]) << pl.shift
                continue
            else:
                raise Uncovered(f"the operand {pl.operand} is a {pl.kind.value} field")
            shift, width = pl.slots[0].value
            bits |= (v & ((1 << pl.bits) - 1)) << (shift + pl.shift)
        # The elements of the spans, in declaration order: the head's free fields, then
        # four to an operand word after the fixed ones (_PyIR_SpanElementAt)
        elements = [h.slot for pl in enc.placements if pl.kind is FieldKind.vector
                    for h in dict(case.vecs)[pl.operand]]
        for j, slot in enumerate(elements):
            if j < len(enc.elements):
                bits |= slot << enc.elements[j].value[0]
            else:
                k = j - len(enc.elements)
                bits |= slot << (64 * (1 + enc.words + k // 4) + 16 + 12 * (k % 4))
        nwords = 1 + enc.words + -(-max(0, len(elements) - len(enc.elements)) // 4)
        for pl in enc.placements:
            if pl.kind is FieldKind.vector and is_args(types[pl.operand]):
                bits |= self.args_words(case, pl.operand)
                flags |= self.args_flags(case, pl.operand)
        for pl in enc.placements:
            if pl.kind is FieldKind.target:
                # The word of the second sentinel, counted from the word after the head
                bits &= ~(((1 << pl.bits) - 1) << pl.slots[0].value[0])
                bits |= nwords << pl.slots[0].value[0]
        head = self.handlers[case.arm] | flags
        bits |= head
        return [bits >> (64 * i) & ((1 << 64) - 1) for i in range(nwords)]

    def args_words(self, case: Case, operand: str) -> int:
        """The operand words of a call word: the handler of each, the slot-class flag of each
        local operand, and IR_FIELD_MAX in the fields that no operand names"""
        els = dict(case.vecs)[operand]
        bits = 0
        for w in range(-(-len(els) // 4)):
            base = 64 * (1 + w)
            bits |= self.cx.k("IR_OPERANDS") << base
            for j in range(4):
                k = 4 * w + j
                if k >= len(els):
                    bits |= 0xFFF << (base + 16 + 12 * j)
                elif els[k].local:
                    bits |= 1 << (base + 9 + j)
        return bits

    def args_flags(self, case: Case, operand: str) -> int:
        """The head flags of a call word: the call's role (no self, or CALL_FUNCTION_EX with
        or without kwargs) and what an executing copy derives, that the call owes a temporary
        other than dst (_PyIR_ExecCallFlags)"""
        els = dict(case.vecs)[operand]
        flags = 0
        if case.arm.startswith("CallEx."):
            flags |= 3 << 14 | (1 << 13 if len(els) == 1 else 0)
        elif dict(case.imms)[f"{operand}.noself"]:
            flags |= 1 << 13
        dst = case.home("dst").slot
        fn = case.home("fn").slot
        if fn >= self.nlocalsplus and fn != dst:
            flags |= 1 << 11
        if any(h.slot >= self.nlocalsplus and h.slot != dst for h in els):
            flags |= 1 << 12
        return flags

    @staticmethod
    def fb_field(case: Case) -> int:
        return FB_FIELD if case.fb is None else FB_OWN

    def return_word(self, slot: int) -> int:
        "A word of Return.Ordinary that returns the home `slot` (a local)"
        return (self.handlers["Return.Ordinary"] | 1 << 9 | slot << 16)

    # The build

    def run_template(self, case: Case) -> Result:
        """The case with the word run by its arm's trace template, in the
        evaluation mode (Python/trace_eval.c), then by the build from
        where the template left it: the same exits and homes as run_build's
        when the template states the arm.  A guard that fails leaves the
        word to the build; a word the template cannot run ends in the exit
        `uncovered`."""
        return self.run_build(case, self.capi.trace_template_run)

    def _build_run(self, case: Case, runner, words: list[int],
                   marker_slots: list[int], sentinels: list[int]):
        objs, state = self.materialize(case)
        slots = [(s, w) for s, w in state.items()]
        slots += [(m, self.int_word(i + 1)) for i, m in enumerate(marker_slots)]
        names = {id(o): n for n, o in objs.items()}
        r = runner(self.template, words + sentinels, slots,
                   [(self.fb_field(case), case.fb or self.header)])
        return objs, names, r

    def _build_marker_run(self, case: Case, runner, words: list[int],
                          marker_slots: list[int]) -> Result:
        exit_names = ["next", "branch"]
        objs, names, (kind, value) = self._build_run(
            case, runner, words, marker_slots,
            [self.return_word(m) for m in marker_slots])
        result = Result("")
        if kind == 2:
            result.exit = f"uncovered: {value}"
            return result
        if kind == 1:
            result.exit = "raise"
            result.exc = (type(value).__name__, str(value))
        else:
            # A word that is not a marker: the arm left the frame by an exit that the
            # sentinels do not catch (a return, a call's entry)
            at = rop_eval.inline_int64(self.cx, value) if rop_eval.is_inline_int(self.cx, value) else 0
            result.exit = exit_names[at - 1] if 0 < at <= len(exit_names) else "other"
        if kind == 1:
            # A raised exception's traceback owns the frame and its homes: collect
            # the cycle that it forms with them
            del value
            gc.collect()
        for n, o in objs.items():
            result.refs[n] = refcount(id(o)) - 1
            result.contents[n] = safe_repr(o)
        return result

    def _build_home_run(self, case: Case, runner, words: list[int],
                        marker_slots: list[int], slot: int):
        objs, names, (kind, value) = self._build_run(
            case, runner, words, marker_slots,
            [self.return_word(slot)] * MARKERS)
        if kind:
            return ("raise",) if kind == 1 else ("uncovered",)
        norm = self.normalize(value, names)
        if rop_eval.owns_count(self.cx, value):
            decref(rop_eval.object_of(self.cx, value))
        return norm

    def run_build(self, case: Case, runner=None) -> Result:
        """The case in the build.  Each run is in a forked child: a home that
        the arm left NULL cannot be returned, and the child's death by SIGSEGV
        says so; a crash in the arm itself is the result `crash`."""
        runner = runner or self.capi.rop_run
        words = self.encode(case)
        marker_slots = [STATE_LOCALS + i for i in range(MARKERS)]

        ok, result = in_child(
            lambda: self._build_marker_run(case, runner, words, marker_slots),
            self.capi)
        if not ok:
            return Result(f"crash {result}")
        if result.exit == "raise" or result.exit.startswith("uncovered"):
            # The frame unwinds: the homes are not observable
            return result
        for operand, home in case.all_homes():
            ok, norm = in_child(
                lambda s=home.slot: self._build_home_run(
                    case, runner, words, marker_slots, s),
                self.capi)
            result.homes[operand] = norm if ok else ("null",)
        return result

    # The evaluator

    def run_eval(self, case: Case) -> Result:
        """The case in the evaluator, on a frame, a thread and a word that are the
        build's own (rop_open), with the homes in the frame's slots"""
        objs, state = self.materialize(case)
        words = self.encode(case) + [self.return_word(STATE_LOCALS + i) for i in range(MARKERS)]
        token, frame, base, site, entry, thread = self.capi.rop_open(
            self.template, words, list(state.items()), [(self.fb_field(case), case.fb or self.header)],
            self.fb_field(case))
        slots = (ctypes.c_uint64 * self.nslots).from_address(base)
        try:
            result = self.eval_open(case, objs, slots, frame, site, entry, thread, len(words) - MARKERS)
        except BaseException:
            # The state is abandoned: its counts leak, and the frame clears empty
            for i in range(self.nslots):
                if not self.is_const_slot(i):
                    slots[i] = 0
            raise
        finally:
            self.capi.rop_close(token)
        return result

    def is_const_slot(self, i: int) -> bool:
        return self.const_first <= i < self.const_first + self.nconst

    def eval_open(self, case: Case, objs, slots, frame: int, site: int, entry: int,
                  thread: int, nwords: int) -> Result:
        program = self.program
        arm = program.arms[case.arm]
        names = {id(o): n for n, o in objs.items()}
        enc = program.encodings[arm.name.split(".")[0]]
        homes = {o: h.slot for o, h in case.homes}
        local = {o: h.local for o, h in case.homes}
        imms = dict(case.imms)
        values = {pl.operand: id(self.names[imms[pl.operand]])
                  for pl in enc.placements if pl.kind is FieldKind.name}
        env = {"thread": thread, "frame": frame, "site": site, "next_head": site + 8 * nwords}
        spans, span_slots, first, args = {}, {}, 0, {}
        ptypes = {p.name: p.type for p in program.families[arm.name.split(".")[0]].params}
        for pl in enc.placements:
            if pl.kind is FieldKind.vector and is_args(ptypes[pl.operand]):
                args[pl.operand] = [(h.slot, h.local) for h in dict(case.vecs)[pl.operand]]
            elif pl.kind is FieldKind.vector:
                els = dict(case.vecs)[pl.operand]
                spans[pl.operand] = (first, len(els))
                span_slots[pl.operand] = [h.slot for h in els]
                first += len(els)
        # The elements of a refined list are homes of their own: an Args's
        # after its self slot, a span's in order
        for r in arm.signature:
            if r.elements is None:
                continue
            els = dict(case.vecs)[r.operand]
            skip = 0 if not is_args(ptypes[r.operand]) or imms.get(f"{r.operand}.noself") else 1
            for e, h in zip(r.elements, els[skip:]):
                homes[e.name], local[e.name] = h.slot, h.local
            if skip:
                # The call's self slot, which a refined `args` names
                homes[SELF_ELEMENT], local[SELF_ELEMENT] = els[0].slot, els[0].local
        ws = WordState(slots, homes, local, imms, entry, values, env, spans,
                       (len(enc.elements), enc.words), span_slots, self.nfixed, args)
        interp = Interpreter(program, self.cx, self.leaves, dealloc, self.handlers)
        self.capi.rop_take_exception()
        outcome = interp.run(arm, ws)
        unverified = ""
        missed = outcome.exit == "miss"
        if missed:
            family = program.families[arm.name.split(".")[0]]
            generic = f"{arm.name.split('.')[0]}.{family.generic}" if family.generic else None
            if generic is None or generic not in program.arms or generic == arm.name:
                unverified = "a miss with no generic arm to continue in"
            else:
                try:
                    outcome = interp.run(program.arms[generic], ws)
                except NotModelled as e:
                    unverified = f"after a miss: {e}"
        if not unverified and outcome.exit not in SIMPLE_EXITS:
            # The build's word goes on somewhere that the harness's sentinels do not catch
            unverified = f"the exit {outcome.exit}"
        result = Result("branch" if outcome.exit == "jump" else outcome.exit,
                        unverified=unverified, missed=missed)
        if outcome.exit == "raise":
            exc = self.capi.rop_take_exception()
            result.exc = (type(exc).__name__, str(exc)) if exc is not None else ("none", "")
            del exc
        for operand, home in case.all_homes():
            if outcome.exit != "raise":
                result.homes[operand] = self.normalize(slots[home.slot], names)
        for n, o in objs.items():
            result.contents[n] = safe_repr(o)
        # The frame's clear: each word that still owns a count drops it
        for i in range(self.nslots):
            if self.is_const_slot(i):
                continue
            rop_eval.close(self.cx, slots[i], dealloc)
            slots[i] = 0
        for n, o in objs.items():
            result.refs[n] = refcount(id(o)) - 1
        return result

    # Comparison

    def compare(self, case: Case) -> list[str]:
        "The differences between the build and the evaluator on a case"
        want = self.run_eval(case)
        got = self.run_build(case)
        out = []
        if want.unverified:
            # The evaluator stopped; only an exit that does not depend on the rest
            return out
        for name in ("exit", "exc", "homes", "refs", "contents"):
            a, b = getattr(want, name), getattr(got, name)
            if a != b:
                out.append(f"{name}: evaluator {a!r}, build {b!r}")
        return out


def in_child(fn, capi):
    """fn() in a forked child: (True, its result), or (False, the signal that
    ended it).  The result goes back pickled over a pipe."""
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(r)
        # A fatal signal here ends the child: faulthandler's handler would wait for the
        # watchdog thread of `--timeout`, which the fork did not copy
        faulthandler.disable()
        capi.rop_die_quietly()
        devnull = os.open(os.devnull, os.O_WRONLY)
        os.dup2(devnull, 2)
        # An arm that waits for something that no one sends ends here
        signal.alarm(10)
        # Whatever happens, the child ends here: one that returned into the caller would
        # carry on the caller's loop as a second copy of it
        code = 1
        try:
            try:
                data = pickle.dumps(fn())
                code = 0
            except BaseException as e:
                if isinstance(e, MemoryError) and str(e).startswith(("load of", "store of")):
                    # The evaluator read memory that no word of the case owns: the fault that
                    # the build takes in the same place
                    os.kill(os.getpid(), signal.SIGSEGV)
                try:
                    data = pickle.dumps(e if isinstance(e, Exception) else RuntimeError(repr(e)))
                except BaseException:
                    data = pickle.dumps(RuntimeError(f"{type(e).__name__}: {e}"))
            os.write(w, data)
        finally:
            os._exit(code)
    os.close(w)
    chunks = []
    with os.fdopen(r, "rb") as f:
        chunks.append(f.read())
    _, status = os.waitpid(pid, 0)
    if os.WIFSIGNALED(status):
        return False, signal.Signals(os.WTERMSIG(status)).name
    code = os.WEXITSTATUS(status)
    if code > 128:
        return False, signal.Signals(code - 128).name
    if not any(chunks):
        return False, "NOOUTPUT"
    out = pickle.loads(b"".join(chunks))
    if code:
        raise out
    return True, out


ADDRESS = re.compile(r"0x[0-9a-fA-F]{6,}")


def stable_repr(obj) -> str:
    "repr(obj), with a set's items in an order that does not depend on their addresses"
    if isinstance(obj, (set, frozenset)):
        return f"{type(obj).__name__}({sorted(stable_repr(x) for x in obj)})"
    return repr(obj)


def safe_repr(obj) -> str:
    try:
        return ADDRESS.sub("0x", stable_repr(obj))
    except Exception as e:
        return f"<{type(e).__name__}>"


# Inputs

# Families whose operands this differential does not build: the field kinds
# that need tables of the code (names, constants), vectors and flags
SIMPLE_EXITS = frozenset(("next", "miss", "raise", "branch", "jump"))
# The exits that leave the frame: the arm's rows retire or hand it over, which the evaluator does
# not stand in for.  A jump lands on the sentinel of a branch's target.
FRAME_EXITS = frozenset(("return", "yield", "exit"))


def operand_plan(program: Program, arm_name: str):
    """The operands of an arm's word as (name, kind, type) triples, or raises
    Uncovered with the reason the differential cannot build the word"""
    arm = program.arms[arm_name]
    family = arm_name.split(".")[0]
    enc = program.encodings[family]
    fam = program.families[family]
    types = {p.name: p.type for p in fam.params}
    leaving = FRAME_EXITS & {t.kind for b in rop_expand.flatten(program, arm).blocks.values()
                             if isinstance((t := b.term), Exit)}
    if leaving:
        raise Uncovered(f"the exit {sorted(leaving)[0]} leaves the frame")
    if family == "CallKw":
        raise Uncovered("the last operand of the args is the index of the keyword names in the constants")
    plan = []
    for pl in enc.placements:
        t = types[pl.operand]
        if pl.kind in (FieldKind.home, FieldKind.imm, FieldKind.target, FieldKind.feedback,
                       FieldKind.name, FieldKind.flag, FieldKind.vector):
            plan.append((pl.operand, pl.kind, t))
        else:
            raise Uncovered(f"the operand {pl.operand} is a {pl.kind.value} field")
    return plan


def fixed_imms(program: Program, arm_name: str) -> dict[str, str]:
    """The enum operand that a member arm of `over(operand: ...)` fixes, with
    its member: the arm assumes the word holds it"""
    arm = program.arms[arm_name]
    base = arm_name[:-len(arm.locals) - 1] if arm.locals else arm_name
    for ms in program.member_sets.values():
        for member, name in ms.arms.items():
            if name == base:
                return {ms.operand: member}
    return {}


def home_kind(t) -> str | None:
    "'src', 'dst', 'local' or 'maybe' for a home operand's type"
    maybe = isinstance(t, WrapType) and t.wrap is Wrap.Maybe
    inner = t.arg if maybe else t
    if not isinstance(inner, HandleType):
        return None
    base = {Handle.Src: "src", Handle.Dst: "dst", Handle.Local: "local",
            Handle.Cell: "cell"}.get(inner.handle)
    if base is None:
        return None
    return "maybe" if maybe else base


# What a loop's receiver holds: an iterable or an iterator; its cursor: a tagged index or nothing
RECEIVERS = [("obj", k) for k in ("list", "tuple", "str", "dict", "range", "iter", "empty_list")]
CURSORS = [("null",), ("index", 0), ("index", 1), ("index", 5)]
INDEXED_RECEIVER_SPECS = [("obj", "list"), ("obj", "tuple"), ("obj", "empty_list")]
CELLS = [("obj", "cell"), ("obj", "empty_cell")]


# What an operand of a declared type (an arm's signature) holds
EXACT = {"list": [("obj", "list"), ("obj", "empty_list")], "tuple": [("obj", "tuple"), ("obj", "empty_tuple")],
         "dict": [("obj", "dict")], "str": [("obj", "str")], "code": [("obj", "code")]}
EXCEPTIONS = [("obj", "exception"), ("obj", "stop")]


def typed_pool(test) -> list[tuple]:
    "The pool of a declared type"
    if test.kind is TestKind.index:
        return CURSORS[1:]
    if test.kind is TestKind.exception:
        return EXCEPTIONS
    if test.builtin is None:
        return POOL
    if test.builtin.name not in EXACT:
        raise Uncovered(f"no pool of exact {test.builtin.name}")
    return EXACT[test.builtin.name]


def pool_for(kind: str, local: bool) -> list[tuple]:
    if kind == "cell":
        return CELLS
    if kind == "dst":
        return [("null",)] + ([("int", 9), ("obj", "list")] if local else [])
    if kind == "maybe":
        return [("null",), ("int", 3), ("obj", "str")]
    return POOL


def imm_pool(program: Program, t) -> list:
    if isinstance(t, ScalarType):
        return [True, False] if t.scalar.value == "Bool" else [0, 1, 2]
    if isinstance(t, EnumType):
        return list(program.enums[t.name].members)
    raise Uncovered(f"an immediate of type {t}")


def entry_bytes(h: Harness, family: str, rng: random.Random) -> bytes | None:
    """The bytes of a site's own feedback entry for a family, laid out from the
    entry layout's members in the build: scalar evidence from a small pool and
    the type versions of the pool's types; pointers and inline values zero.  None
    where the family's entry is only the shared header."""
    fb = next((p for p in h.program.families[family].params
               if isinstance(p.type, SchemaType) and p.type.ctor is SchemaCtor.Fb), None)
    lay = h.program.layouts.of_schema_type(fb.type) if fb is not None else None
    if lay is None or not lay.fields:
        return None
    buf = bytearray(h.cx.build.sizes[lay.name])
    at = h.cx.off("FbHeader.counter")
    buf[at:at + 2] = h.cx.k("UNREACHABLE_BACKOFF").to_bytes(2, "little")
    for f in lay.fields:
        if not isinstance(f.kind, ScalarType):
            continue
        size = h.cx.build.sizes[f"{lay.name}.{f.name}"]
        value = rng.choice(h.versions) if size >= 4 and rng.random() < 0.5 else rng.choice((0, 1, 2))
        at = h.cx.off(f"{lay.name}.{f.name}")
        buf[at:at + size] = (value % (1 << (8 * size))).to_bytes(size, "little")
    return bytes(buf)


def inputs(h: Harness, arm_name: str, count: int = 24) -> list[Case]:
    """The cases of an arm: a fixed seeded sample of the product of its
    operands' pools.  A local takes a slot from 0, a temporary one from nfixed."""
    program, nfixed, nnames = h.program, h.nfixed, len(h.names)
    plan = operand_plan(program, arm_name)
    fixed = fixed_locals(program, program.arms[arm_name])
    fixed_enum = fixed_imms(program, arm_name)
    # The arm's signature: a refined list has exactly its elements, and a
    # typed operand or element draws from its type's pool
    refined = {r.operand: r for r in program.arms[arm_name].signature}
    rng = random.Random(arm_name)
    cases = []
    for _ in range(count):
        homes, imms, vecs = [], [], []
        nlocal = ntemp = 0
        # One count for every span of a word: a Move pairs its elements one to one, which only
        # the row's comment says (the build asserts it)
        count_of_spans = rng.choice((0, 1, 2, 3, 3))
        for name, kind, t in plan:
            if kind is FieldKind.flag:
                imms.append((name, rng.choice(imm_pool(program, t))))
            elif kind is FieldKind.vector and is_args(t):
                # A call's operands: the self slot (unless the word says it has none), then the
                # arguments; a CALL_FUNCTION_EX word's are the iterable and, unless the word says
                # it has none, the kwargs mapping
                ex = arm_name.startswith("CallEx.")
                noself = ex or rng.random() < 0.4
                elements = refined[name].elements if name in refined else None
                n = (rng.choice((1, 2)) if ex else (0 if noself else 1)
                     + (len(elements) if elements is not None else rng.choice((0, 1, 2, 3))))
                els = []
                for i in range(n):
                    local = nlocal < STATE_LOCALS and rng.random() < 0.5
                    if local:
                        slot, nlocal = nlocal, nlocal + 1
                    else:
                        slot, ntemp = nfixed + ntemp, ntemp + 1
                    pool = (([("obj", "tuple"), ("obj", "list"), ("obj", "str")] if i == 0
                             else [("obj", "dict"), ("obj", "object")]) if ex
                            else POOL + [("null",)] if i == 0 and not noself else POOL)
                    if elements is not None and i >= (0 if noself else 1):
                        test = elements[i - (0 if noself else 1)].test
                        pool = typed_pool(test) if test is not None else POOL
                    els.append(Home(slot, local, rng.choice(pool)))
                vecs.append((name, tuple(els)))
                imms.append((f"{name}.noself", noself))
            elif kind is FieldKind.vector:
                hk = home_kind(t.arg)
                els = []
                elements = refined[name].elements if name in refined else None
                for k in range(len(elements) if elements is not None else count_of_spans):
                    local = nlocal < STATE_LOCALS and (hk == "local" or rng.random() < 0.5)
                    if local:
                        slot, nlocal = nlocal, nlocal + 1
                    else:
                        slot, ntemp = nfixed + ntemp, ntemp + 1
                    test = elements[k].test if elements is not None else None
                    els.append(Home(slot, local, rng.choice(
                        typed_pool(test) if test is not None else pool_for(hk, local))))
                vecs.append((name, tuple(els)))
            elif kind is FieldKind.home and group_parts(t):
                # A home group: adjacent temporaries from the field's slot on, the cursor a
                # tagged index or nothing; the word defines an Out group, so it starts empty
                parts = group_parts(t)
                chosen = {}
                for i, part in enumerate(parts):
                    pool = ([("null",)] if is_out(t) else CURSORS if part == "cursor"
                            else RECEIVERS if part == "receiver" else POOL)
                    # The opens' guarantee (INDEXED_RECEIVERS): an exact list
                    # or tuple receiver has a tagged-index cursor, and an
                    # iterator a vacant one
                    if part == "cursor" and not is_out(t):
                        pool = (CURSORS[1:] if chosen.get("receiver") in INDEXED_RECEIVER_SPECS
                                else CURSORS[:1])
                    chosen[part] = rng.choice(pool)
                    homes.append((f"{name}.{part}", Home(nfixed + ntemp + i, False, chosen[part])))
                ntemp += len(parts)
            elif kind is FieldKind.home:
                hk = home_kind(t)
                if hk is None:
                    raise Uncovered(f"a home of type {t}")
                local = hk in ("local", "cell") or fixed.get(name, rng.random() < 0.5)
                callee = name == "fn" and "args" in {n for n, _, _ in plan}
                if local:
                    slot, nlocal = nlocal, nlocal + 1
                else:
                    slot, ntemp = nfixed + ntemp, ntemp + 1
                test = refined[name].test if name in refined else None
                homes.append((name, Home(slot, local, rng.choice(
                    typed_pool(test) if test is not None
                    else CALLEES + POOL[:6] if callee else pool_for(hk, local)))))
            elif kind is FieldKind.target:
                # The target counts from the word after the head: the second
                # sentinel, after a head with its payload words
                imms.append((name, program.encodings[arm_name.split(".")[0]].words + 1))
            elif kind is FieldKind.name:
                imms.append((name, rng.randrange(nnames)))
            elif kind is FieldKind.imm:
                test = refined[name].test if name in refined else None
                pool = list(test.members) if test is not None else imm_pool(program, t)
                imms.append((name, fixed_enum.get(name) or rng.choice(pool)))
        cases.append(Case(arm_name, tuple(homes), tuple(imms),
                          entry_bytes(h, arm_name.split(".")[0], rng), tuple(vecs)))
    return cases


@dataclass
class ArmReport:
    arm: str
    status: str                     # covered, uncovered, mismatch
    reason: str = ""
    cases: int = 0
    unverified: int = 0
    invalid: int = 0
    hits: int = 0
    asserted: int = 0
    reasons: dict[str, int] = field(default_factory=dict)
    mismatches: list[str] = field(default_factory=list)


def sweep_template(h: Harness, arm: str, count: int = 4) -> ArmReport:
    """The arm's trace template in the evaluation mode against the build, on
    the cases that sweep_arm draws: the template's exits, homes, exception
    and counts are the interpreter's.  A case the template cannot run (a row
    with no out-of-line copy, an exit it does not model) is unverified."""
    try:
        cases = inputs(h, arm, count * 30)
    except Uncovered as e:
        return ArmReport(arm, "uncovered", str(e))
    report = ArmReport(arm, "covered")
    for case in cases:
        if report.cases >= count:
            break
        got = h.run_build(case)
        if got.exit.startswith("crash"):
            # Outside the arm's contract
            report.invalid += 1
            if report.invalid >= 3 and report.cases == 0:
                break
            continue
        want = h.run_template(case)
        if want.exit.startswith("uncovered"):
            report.unverified += 1
            reason = want.exit.removeprefix("uncovered: ")
            report.reasons[reason] = report.reasons.get(reason, 0) + 1
            continue
        report.cases += 1
        report.hits += 1
        diff = [f"{n}: template {getattr(want, n)!r}, build {getattr(got, n)!r}"
                for n in ("exit", "exc", "homes", "refs", "contents")
                if getattr(want, n) != getattr(got, n)]
        if diff:
            report.status = "mismatch"
            report.mismatches.append(f"{case}: " + "; ".join(diff))
    if report.cases == 0 and report.status == "covered":
        report.status = "uncovered"
        report.reason = ", ".join(report.reasons) or "no case the build accepts"
    return report


def sweep_arm(h: Harness, arm: str, count: int = 8) -> ArmReport:
    """Run the cases of one arm; the report says what was covered.  The inputs
    are a seeded sample, sifted by the evaluator for `count` that the arm
    accepts and a few that it misses on.  Both sides run in forked children: an
    input that ends both in a crash is outside the arm's contract (the
    compiler never emits it) and counts as invalid."""
    try:
        cases = inputs(h, arm, count * 30)
    except Uncovered as e:
        return ArmReport(arm, "uncovered", str(e))
    report = ArmReport(arm, "covered")
    hits = misses = 0
    max_misses = max(2, count // 4)
    for case in cases:
        if hits >= count and misses >= max_misses:
            break
        try:
            ok, want = in_child(lambda: h.run_eval(case), h.capi)
        except NotModelled as e:
            return ArmReport(arm, "uncovered", str(e))
        except Precondition:
            report.invalid += 1
            continue
        if ok and want.missed:
            if misses >= max_misses:
                continue
            misses += 1
        elif ok:
            if hits >= count:
                continue
            hits += 1
        if ok and want.unverified:
            report.unverified += 1
            report.reasons[want.unverified] = report.reasons.get(want.unverified, 0) + 1
            continue
        got = h.run_build(case)
        crashed = got.exit.startswith("crash")
        if ok and crashed and got.exit.endswith(("SIGABRT", "SIGSEGV")):
            # An assertion of the build that no row's `requires` states, or on a build without
            # assertions the fault that follows
            report.asserted += 1
            continue
        if not ok:
            if crashed:
                report.invalid += 1
                if report.invalid >= 3 and report.cases == 0:
                    # A fatal error costs a second: the pool does not suit the arm
                    break
            elif want == "SIGABRT":
                # A row's assertion that no `requires` states, hit in the evaluator's C call
                report.asserted += 1
            else:
                report.status = "mismatch"
                report.mismatches.append(f"{case}: the evaluator ended with {want}, "
                                         f"the build took the exit {got.exit}")
            continue
        report.cases += 1
        report.hits += not want.missed
        diff = [f"{n}: evaluator {getattr(want, n)!r}, build {getattr(got, n)!r}"
                for n in ("exit", "exc", "homes", "refs", "contents")
                if getattr(want, n) != getattr(got, n)]
        if diff:
            report.status = "mismatch"
            report.mismatches.append(f"{case}: " + "; ".join(diff))
    if report.cases == 0 and report.status == "covered":
        report.status = "uncovered"
        report.reason = ("every input missed to a generic arm that is not modelled"
                         if report.unverified else "the inputs end both sides in a crash: "
                         "the arm assumes more of its operands than the pool gives")
    return report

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
import os
import pickle
import random
import signal
from collections.abc import Callable
from dataclasses import dataclass, field

import rop_eval
from rop_catalog import FieldKind, Handle, Slot, Wrap
from rop_check import Program, fixed_locals, locals_operands
from rop_eval import (CLeaves, Context, Interpreter, NotModelled, Precondition, Outcome, WordState, bits_f64,
                      f64_bits, s64, u64)
from rop_model import EnumType, HandleType, ScalarType, WrapType

# The template: a function with locals and, held by its nested calls, temporaries
LOCALS = 12
TEMPLATE_SOURCE = (
    "def template(%s):\n" % ",".join(f"a{i}" for i in range(LOCALS))
    + "".join(f"    a{i % LOCALS} = a{(i + 1) % LOCALS} + a{(i + 2) % LOCALS}\n" for i in range(30))
    + "    return f(" + ",".join(f"g(a{i % LOCALS})" for i in range(24)) + ")\n"
)
# Locals reserved for the markers that the sentinel words return
MARKERS = 2
STATE_LOCALS = LOCALS - MARKERS
STATE_TEMPS = 20
# The feedback entry's field: IR_FB_SHARED, the header that a site with no entry of its
# own shares.  It never triggers specialisation and nothing but its header is written.
FB_FIELD = 4095

dealloc_api = ctypes.pythonapi._Py_Dealloc
dealloc_api.argtypes = [ctypes.c_void_p]
decref = ctypes.pythonapi.Py_DecRef
decref.argtypes = [ctypes.c_void_p]
incref = ctypes.pythonapi.Py_IncRef
incref.argtypes = [ctypes.c_void_p]


def refcount(obj_id: int) -> int:
    return ctypes.c_int64.from_address(obj_id).value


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
}
# Words a home may hold: ("int", n), ("float", d), ("none",), ("true",), ("false",),
# ("null",), ("obj", key)
POOL: list[tuple] = [
    ("int", 0), ("int", 1), ("int", -1), ("int", 7), ("int", 2**49), ("int", -2**50),
    ("float", 0.5), ("float", -2.0), ("float", 1e300), ("float", float("inf")),
    ("none",), ("true",), ("false",),
    ("obj", "list"), ("obj", "empty_list"), ("obj", "tuple"), ("obj", "str"), ("obj", "dict"),
    ("obj", "bigint"), ("obj", "nan"), ("obj", "object"), ("obj", "holder"),
]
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
    # The bytes of the feedback entry that the family's fb operand names; None
    # is the shared header (Harness.header)
    fb: bytes | None = None

    def home(self, operand: str) -> Home:
        return dict(self.homes)[operand]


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
        (self.nlocalsplus, self.nfixed, self.nslots, _, _) = capi.rop_shape(self.template)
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
        for operand, home in case.homes:
            kind = home.spec[0]
            if kind == "null":
                w = 0
            elif kind == "int":
                w = self.int_word(home.spec[1])
            elif kind == "float":
                w = self.float_word(home.spec[1])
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
        return ("new", type(obj).__name__, repr(obj))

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
                home = case.home(pl.operand)
                v = home.slot
                slot = pl.slots[0]
                if slot.word == 0 and home.local:
                    flags |= {Slot.A: 1 << 9, Slot.B: 1 << 10, Slot.C: 1 << 11,
                              Slot.D: 1 << 12}[slot]
            elif pl.kind is FieldKind.target:
                v = values[pl.operand] & ((1 << pl.bits) - 1)
            elif pl.kind is FieldKind.feedback:
                v = FB_FIELD
            elif pl.kind is FieldKind.imm:
                v = values[pl.operand]
                if isinstance(v, str):
                    v = self.cx.enum(types[pl.operand].name, v)
                v = int(v)
            else:
                raise Uncovered(f"the operand {pl.operand} is a {pl.kind.value} field")
            shift, width = pl.slots[0].value
            bits |= (v & ((1 << pl.bits) - 1)) << (shift + pl.shift)
        head = self.handlers[case.arm] | flags
        bits |= head
        return [bits >> (64 * i) & ((1 << 64) - 1) for i in range(enc.words + 1)]

    def return_word(self, slot: int) -> int:
        "A word of Return.Ordinary that returns the home `slot` (a local)"
        return (self.handlers["Return.Ordinary"] | 1 << 9 | slot << 16)

    # The build

    def run_template(self, case: Case) -> Result:
        """The case with the word run by its arm's trace template, in the
        evaluation mode (Python/trace_compile.c), then by the build from
        where the template left it: the same exits and homes as run_build's
        when the template states the arm.  A guard that fails leaves the
        word to the build; a word the template cannot run ends in the exit
        `uncovered`."""
        return self.run_build(case, self.capi.trace_template_run)

    def run_build(self, case: Case, runner=None) -> Result:
        """The case in the build.  Each run is in a forked child: a home that
        the arm left NULL cannot be returned, and the child's death by SIGSEGV
        says so; a crash in the arm itself is the result `crash`."""
        runner = runner or self.capi.rop_run
        words = self.encode(case)
        marker_slots = [STATE_LOCALS + i for i in range(MARKERS)]
        exit_names = ["next", "branch"]

        def run(sentinels: list[int]):
            objs, state = self.materialize(case)
            slots = [(s, w) for s, w in state.items()]
            slots += [(m, self.int_word(i + 1)) for i, m in enumerate(marker_slots)]
            names = {id(o): n for n, o in objs.items()}
            r = runner(self.template, words + sentinels, slots,
                       [(FB_FIELD, case.fb or self.header)])
            return objs, names, r

        def marker_run() -> Result:
            objs, names, (kind, value) = run([self.return_word(m) for m in marker_slots])
            result = Result("")
            if kind == 2:
                result.exit = f"uncovered: {value}"
                return result
            if kind == 1:
                result.exit = "raise"
                result.exc = (type(value).__name__, str(value))
            else:
                result.exit = exit_names[rop_eval.inline_int64(self.cx, value) - 1]
            if kind == 1:
                # A raised exception's traceback owns the frame and its homes: collect
                # the cycle that it forms with them
                del value
                gc.collect()
            for n, o in objs.items():
                result.refs[n] = refcount(id(o)) - 1
                result.contents[n] = safe_repr(o)
            return result

        def home_run(slot: int):
            objs, names, (kind, value) = run([self.return_word(slot)] * MARKERS)
            if kind:
                return ("raise",) if kind == 1 else ("uncovered",)
            norm = self.normalize(value, names)
            if rop_eval.owns_count(self.cx, value):
                decref(rop_eval.object_of(self.cx, value))
            return norm

        ok, result = in_child(marker_run, self.capi)
        if not ok:
            return Result(f"crash {result}")
        if result.exit == "raise" or result.exit.startswith("uncovered"):
            # The frame unwinds: the homes are not observable
            return result
        for operand, home in case.homes:
            ok, norm = in_child(lambda: home_run(home.slot), self.capi)
            result.homes[operand] = norm if ok else ("null",)
        return result

    # The evaluator

    def run_eval(self, case: Case) -> Result:
        program = self.program
        arm = program.arms[case.arm]
        objs, state = self.materialize(case)
        names = {id(o): n for n, o in objs.items()}
        slots = (ctypes.c_uint64 * self.nslots)()
        for s, w in state.items():
            slots[s] = w
        enc = program.encodings[arm.name.split(".")[0]]
        homes = {o: h.slot for o, h in case.homes}
        local = {o: h.local for o, h in case.homes}
        imms = dict(case.imms)
        fb = case.fb or self.header
        entry = ctypes.create_string_buffer(fb, len(fb))
        ws = WordState(slots, homes, local, imms, ctypes.addressof(entry))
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
        result = Result(outcome.exit, unverified=unverified, missed=missed)
        if outcome.exit == "raise":
            exc = self.capi.rop_take_exception()
            result.exc = (type(exc).__name__, str(exc)) if exc is not None else ("none", "")
            del exc
        for operand, home in case.homes:
            if outcome.exit != "raise":
                result.homes[operand] = self.normalize(slots[home.slot], names)
        for n, o in objs.items():
            result.contents[n] = safe_repr(o)
        # The frame's clear: each word that still owns a count drops it
        for i in range(self.nslots):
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
        capi.rop_die_quietly()
        devnull = os.open(os.devnull, os.O_WRONLY)
        os.dup2(devnull, 2)
        # An arm that waits for something that no one sends ends here
        signal.alarm(10)
        try:
            data = pickle.dumps(fn())
            os.write(w, data)
            code = 0
        except BaseException as e:
            os.write(w, pickle.dumps(e if isinstance(e, Exception) else RuntimeError(repr(e))))
            code = 1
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
    out = pickle.loads(b"".join(chunks))
    if code:
        raise out
    return True, out


def safe_repr(obj) -> str:
    try:
        return repr(obj)
    except Exception as e:
        return f"<{type(e).__name__}>"


# Inputs

# Families whose operands this differential does not build: the field kinds
# that need tables of the code (names, constants), vectors and flags
SIMPLE_EXITS = frozenset(("next", "miss", "raise", "branch"))


def operand_plan(program: Program, arm_name: str):
    """The operands of an arm's word as (name, kind, type) triples, or raises
    Uncovered with the reason the differential cannot build the word"""
    arm = program.arms[arm_name]
    family = arm_name.split(".")[0]
    enc = program.encodings[family]
    fam = program.families[family]
    types = {p.name: p.type for p in fam.params}
    plan = []
    for pl in enc.placements:
        t = types[pl.operand]
        if pl.kind in (FieldKind.home, FieldKind.imm, FieldKind.target, FieldKind.feedback):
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
    base = {Handle.Src: "src", Handle.Dst: "dst", Handle.Local: "local"}.get(inner.handle)
    if base is None:
        return None
    return "maybe" if maybe else base


def pool_for(kind: str, local: bool) -> list[tuple]:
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


def inputs(program: Program, arm_name: str, nfixed: int, count: int = 24) -> list[Case]:
    """The cases of an arm: a fixed seeded sample of the product of its
    operands' pools.  A local takes a slot from 0, a temporary one from nfixed."""
    plan = operand_plan(program, arm_name)
    fixed = fixed_locals(program, program.arms[arm_name])
    fixed_enum = fixed_imms(program, arm_name)
    rng = random.Random(arm_name)
    cases = []
    for _ in range(count):
        homes, imms = [], []
        nlocal = ntemp = 0
        for name, kind, t in plan:
            if kind is FieldKind.home:
                hk = home_kind(t)
                if hk is None:
                    raise Uncovered(f"a home of type {t}")
                local = hk == "local" or fixed.get(name, rng.random() < 0.5)
                if local:
                    slot, nlocal = nlocal, nlocal + 1
                else:
                    slot, ntemp = nfixed + ntemp, ntemp + 1
                homes.append((name, Home(slot, local, rng.choice(pool_for(hk, local)))))
            elif kind is FieldKind.target:
                # The target counts from the word after the head: the second
                # sentinel, after a head with its payload words
                imms.append((name, program.encodings[arm_name.split(".")[0]].words + 1))
            elif kind is FieldKind.imm:
                imms.append((name, fixed_enum.get(name) or rng.choice(imm_pool(program, t))))
        cases.append(Case(arm_name, tuple(homes), tuple(imms)))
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
        cases = inputs(h.program, arm, h.nfixed, count * 30)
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
        cases = inputs(h.program, arm, h.nfixed, count * 30)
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
        if ok and crashed and got.exit.endswith("SIGABRT"):
            # An assertion of the build that no row's `requires` states
            report.asserted += 1
            continue
        if not ok:
            if crashed:
                report.invalid += 1
                if report.invalid >= 3 and report.cases == 0:
                    # A fatal error costs a second: the pool does not suit the arm
                    break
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

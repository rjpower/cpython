"""The tracing JIT's op table, written from the checked `Program`.

A trace holds body ops and `trace` ops (pyjit/design/jit.md 4.3).  This
module states which: the built-in body ops of the language, every
`extern` row of the `.rop` sources, and the `trace`
dialect, a closed catalog here.  It writes three products:

- `write_header`: `Include/internal/pycore_jit_ops.h`, the op ids
  (`_PyJIT_OP_<dialect>_<Name>`) and the
  field ids (`_PyJIT_FIELD_<Layout>_<field>`).
- `write_views`: `Include/internal/pycore_jit_views.h`, which
  pycore_jit_ir.h includes after the IR's types: for each op a view (a
  struct of its named operands and its named immediate, read from an
  instruction, with an assert-build check of the op) and a builder (the
  instruction and operands of a named emission).  Every op names its
  operands: a row's by its signature, the others in `BUILTIN_OPS` and
  `TRACE_OPS`; `check_names` refuses a missing or repeated name.
- `write_table`: `Python/generated_trace_ops.c.h`, which Python/trace_ir.c
  includes: a descriptor per op (operand and result representations, the
  cases' payload representations, effects, lowering, and what the optimizer
  reads of the contract: the fields it writes, the operands it spends,
  whether its result is a new object), its facts (what it requires of its
  operands, what each case ensures of its payload or its operands, and what
  a `test` row's true result establishes), the facts' implications, a
  descriptor per
  field (offset, width, signedness, shape), and each called row's call: the
  C function's address, its C signature (`_PyTraceCSig`, `call_csig`,
  printed from `c_signature`, the list the prototype is printed from,
  through one table of C types, `C_SCALARS`, `BY_VALUE`, `RESULT_STRUCTS`),
  which the backend's classifier (Python/trace_abi.c) places, and each
  case's outcome (`row_outcomes`): the tests of the C result that select it
  and the word that is its payload.

A `machine` row (lib/machine.rop) declares an op that the backend lowers to
machine code (rop_machine; a `lower` row names the function of the target
that encodes it); every other row with a C body is called, directly, under
its own prototype.  A row whose call cannot
be described (a transfer row, a value span, a parameter with no C type) has
no lowering, and the product lists it.

What a call leaves, as words (`Part`, `_PyTRACE_PART_*`): its result
registers (R0, R1: a scalar, or the two words of a pair such as
`_PyStatusValue`), the words of its result area (M0-M2: what an out
parameter or a result of three words wrote), and the address of the op's
out slot (SLOT).  Each case's outcome is at most two tests of those words,
each at its C width, which hold together exactly when the C function took
the case, and the word that is its payload, extended from its width.  The
backend emits the tests of the case a trace follows; `_PyTrace_CallOutcome`
(Python/trace_ir.c) decodes any case from the words, for an exit and for
the adapters.

In an assert build each call runs under its extern's honesty scope
(pycore_honesty.h): the table names the events the extern's effects forbid
(`call_scope`, `_PyJitOpInfo.scope`), the backend sets the scope around
the call, and the adapters call through `_PyRop_Extern`.

What is more than a word:

- A struct (a `Recipe<S>`, its layout's C struct) is held in a slot that
  the trace owns (`trace.Slot`, bytes of the trace's machine frame, zeroed
  where it is defined); the operand is the slot's address, the op's
  `structs` has its bit, and `struct_size` is sizeof(T), the slot the log
  compiler fills from a recipe the word made (fb.MakeRecipe).  The C
  function takes it by value: a recipe is over two words, so the call
  passes its words in memory, copied from the slot.  A struct payload is
  written to the op's out slot, its last operand (`out_slot`, `out_size`
  bytes), which is the C function's out parameter; the case's payload is
  the slot's address (SLOT).  fb.Load of a recipe that is a slot loads the
  field from it.
- A span of owners (`Span<O>`, C `_PyRopItems`, three words: a memory
  result or an out parameter's, in the result area) is its items: the
  payload is the items' address when the span holds nothing (its hold word
  is null); a span that holds its container (a count of it, or a staged
  copy) is one more case after the declared ones, whose payload is the
  hold, an owner.
- A case's second payload word is written to the op's out slot (8 bytes),
  the C function's out parameter; the log compiler loads it from the slot
  after the call (`out_size` 8, no struct).  Only a followed case reads
  it: a case not followed whose second word is an owner leaves the trace
  through a path the compiler refuses.
- Any other out parameter (a word) points into the result area (M0).

The log compiler's fold and evaluation mode never call a C function through
a function-pointer cast.  Each called row has an evaluation adapter,
`void _PyTraceEval_N(const uint64_t *args, uint64_t *parts)`, which the op
table names (`_PyJitOpInfo.eval`), which converts operand k, a word
`args[k]`, to the C function's parameter k, calls it under its prototype and
writes the parts it leaves (adapter_lines).  Its operand k has the rep of
the table's `args[k]`:

- an integer: a cast of the word to the parameter's C type;
- a pointer: the word as an address, cast to the parameter's pointer type;
- a double: the word's bits as a double (`_PyTrace_BitsDouble`);
- a PyValue or PyValueBorrow: the word as `bits`;
- a struct: the word is the address of its slot, read by value;
- the out slot, the last operand: the word is the slot's address, passed as
  the out parameter;
- a span is a result only.
"""

import enum
from dataclasses import dataclass
from typing import TextIO

from generators_common import write_header as write_generated_header
from rop_catalog import (CONVENTIONS, BuiltinType, CReturn, CSource, CTest, Effect, Handle,
                         LayoutRole, Mutability, RowKind, Scalar, SchemaCtor, Wrap)
from rop_cgen import (TOKENS, Unsupported, c_type, c_signature, honesty_forbid,
                      scoped_call, value_span)
from rop_check import FRAME_ALLOCATE, Program, allocator_name, is_args
from rop_eval_table import INTEGERS
from rop_model import (RESULT_CASE, Build, ArrayKind, Cases, Extern, FactUse, GuardedKind, HandleType,
                       InlineKind, Layout, LayoutField, LayoutRef, LayoutType, MachineRow, PtrKind,
                       Returns, ScalarType, SchemaType, Type, WordKind, WrapType)
import rop_layouts
from rop_facts import (COMPACT_ASCII, EXACT_ANY_DICT, EXACT_ANY_SET, HAS_ITERNEXT_VALUE,
                       IMMORTAL, ITER_BY_INDEX, ITER_SELF, INT_OUTSIDE_INLINE, IS_EXACT,
                       IS_INLINE_FLOAT, IS_INLINE_INT, IS_INLINE_NUMBER, IS_OBJECT,
                       IS_TAGGED_INDEX, NOT_NAN, PRESENT, UNCOUNTED, FactT, implied)


class Rep(enum.Enum):
    """The machine form of a value (_PyJitRep): a word, a pointer, an
    integer, a Bool, a Scaled51, a Size and a double.  ANY: a built-in op
    that takes whatever its operands are."""
    NONE = 0
    WORD = 1
    PTR = 2
    I64 = 3
    BOOL = 4
    SCALED = 5
    SIZE = 6
    F64 = 7
    ANY = 8


class Lowering(enum.Enum):
    NONE = 0        # not lowered: a trace that holds it does not compile
    MACHINE = 1     # machine code (Python/trace_x64.c)
    CALL = 2        # a call of the row's C function, in the C convention


class MemRole(enum.IntEnum):
    NONE = 0
    LOAD = 1
    STORE = 2
    INIT = 3


class MemKind(enum.IntEnum):
    NONE = 0
    FIELD = 1       # domain field ops (obj.*Field, frame.*Slot, frame.*Hdr, thread.*, cache.*)
    RAW = 2         # mem.{Load,Store}{8,16,32,64}
    TPL = 3         # tpl.{Load,Store}


class FieldDomain(enum.IntEnum):
    """Disjoint storage domains for named-field ops (_PyJitFieldDomain)."""
    NONE = 0
    OBJ = 1         # PyObject* & runtime/auxiliary heap structs
    FRAME_SLOT = 2  # Frame.slots[] register file
    FRAME_HDR = 3   # Frame.* activation-record header fields
    THREAD = 4      # Thread.*, ThreadImpl.*, Interp.* execution state
    CACHE = 5       # Inline caches (*Entry, Callee, FbHeader, FbPoly, *Recipe)


CACHE_LAYOUTS = frozenset(("Callee", "FbHeader", "FbPoly"))
THREAD_LAYOUTS = frozenset(("Thread", "ThreadImpl", "Interp"))


def field_domain(lay: Layout, f: LayoutField) -> FieldDomain:
    """Derive the canonical disjoint storage domain for layout field lay.f."""
    if lay.name == "Frame":
        return FieldDomain.FRAME_SLOT if f.name == "slots" else FieldDomain.FRAME_HDR
    if lay.name in THREAD_LAYOUTS or lay.parent == "Thread":
        return FieldDomain.THREAD
    if lay.role in (LayoutRole.entry, LayoutRole.recipe) or lay.name in CACHE_LAYOUTS:
        return FieldDomain.CACHE
    return FieldDomain.OBJ


def domain_field_op(domain: FieldDomain, kind: str, is_addr: bool = False) -> str:
    """Map a (FieldDomain, 'load'|'store'|'init', is_addr) triple to its JIT IR op."""
    if kind == "load":
        if domain is FieldDomain.FRAME_SLOT:
            return "frame.SlotAddr" if is_addr else "frame.LoadSlot"
        if domain is FieldDomain.FRAME_HDR:
            return "frame.LoadHdr"
        if domain is FieldDomain.THREAD:
            return "thread.Load"
        if domain is FieldDomain.CACHE:
            return "cache.Load"
        return rop_layouts.LOAD_FIELD
    if kind == "store":
        if domain is FieldDomain.FRAME_SLOT:
            return "frame.WriteSlot"
        if domain is FieldDomain.FRAME_HDR:
            return "frame.WriteHdr"
        if domain is FieldDomain.THREAD:
            return "thread.Write"
        if domain is FieldDomain.CACHE:
            return "cache.Store"
        return rop_layouts.STORE_FIELD
    if kind == "init":
        if domain is FieldDomain.FRAME_SLOT:
            return "frame.WriteSlot"
        if domain is FieldDomain.FRAME_HDR:
            return "frame.InitHdr"
        if domain is FieldDomain.THREAD:
            return "thread.Write"
        if domain is FieldDomain.CACHE:
            return "cache.Store"
        return rop_layouts.INIT_FIELD
    raise ValueError(f"unknown field op kind: {kind!r}")


class CallHomes(enum.Enum):
    """How an Args-taking call extern handles caller operand homes
    (`call_homes(...)` in Python/register_ops/calls.rop; JitCallHomes in jit_ir.h)."""
    NONE = "none"
    BORROW = "borrow"
    TRANSFER = "transfer"
    PUSH_INIT = "push_init"
    TRANSFER_INIT = "transfer_init"
    BORROW_RETIRE_ERROR = "borrow_retire_error"


# Builtin / core ops whose WORD operands accept Maybe<B>/Maybe<O> (PyValue_NULL).
BUILTIN_MAYBE_ARGS: dict[str, int] = {
    "own.Dup": 0x1,
    "own.Close": 0x1,
    "core.Phi": 0x3,
    "frame.WriteSlot": 0x2,
    "obj.StoreField": 0x2,
    "obj.InitField": 0x2,
    "mem.Store64": 0x2,
    "tpl.Store": 0x1,
    "trace.Result": 0x1,
    "arith.Eq": 0x3,
    "arith.Ne": 0x3,
    "arith.And": 0x3,
    "arith.Or": 0x3,
    "arith.Xor": 0x3,
    "arith.Add": 0x3,
    "arith.Sub": 0x3,
}


class ImmediateKind(enum.IntEnum):
    """Semantic kind of an instruction's `ins->imm` field (_PyJitOpImmKind).

    Every op whose generated builder takes an `int64_t` immediate (`Entry.imm`
    is not None) plus `own.Close` (optional packed drain/type/safe-dealloc
    flags, default 0) maps to a distinct non-NONE kind; all other ops use NONE.
    """
    NONE = 0
    CONSTANT_BITS = 1    # core.Const (`value`)
    FIELD_AT = 2         # domain field ops (`at` / `slot`: const index or -1)
    BYTE_OFFSET = 3      # mem.{Load,Store}{8,16,32,64}, mem.Prefetch (`offset`)
    TEMPLATE_SLOT = 4    # tpl.{Load,Store} (`slot`)
    CASE_INDEX = 5       # multi-case ops (`ncase`)
    CLOSE_FLAGS = 6      # own.Close (packed drain/type/safe-dealloc flags; 0 = default)
    PHI_FLAGS = 7        # core.Phi (`not_nan`; 0 = default)
    FLUSH_WINDOW = 8     # trace.Flush (_PyTraceFlushKind `window`; 0 = default ALL)
    STACK_SLOT_SIZE = 9  # core.Slot (`size` in bytes)
    FRAME_SKIP = 10      # frame.Allocate (`skip` leading zero-init count)
    KERNEL_INDEX = 11    # trace.{Arg,Result} (`index`)
    DRAIN_FLAGS = 12     # own.DrainFence (`flags`: 0=finalizers, 1=+switch)


class OpNamespace(enum.IntEnum):
    """Canonical JIT operation namespaces (_PyJitOpNamespace)."""
    ARITH = 0
    BUILTINS = 1
    CACHE = 2
    CALL = 3
    CORE = 4
    FB = 5
    FRAME = 6
    MATH = 7
    MEM = 8
    OBJ = 9
    OWN = 10
    TEST = 11
    THREAD = 12
    TPL = 13
    TRACE = 14
    VAL = 15
    UNKNOWN = 16


OP_NAMESPACE_BY_PREFIX: dict[str, OpNamespace] = {
    "arith": OpNamespace.ARITH,
    "builtins": OpNamespace.BUILTINS,
    "cache": OpNamespace.CACHE,
    "call": OpNamespace.CALL,
    "core": OpNamespace.CORE,
    "fb": OpNamespace.FB,
    "frame": OpNamespace.FRAME,
    "math": OpNamespace.MATH,
    "mem": OpNamespace.MEM,
    "obj": OpNamespace.OBJ,
    "own": OpNamespace.OWN,
    "test": OpNamespace.TEST,
    "thread": OpNamespace.THREAD,
    "tpl": OpNamespace.TPL,
    "trace": OpNamespace.TRACE,
    "val": OpNamespace.VAL,
}


class UnloweredReason(enum.Enum):
    """Explicit classification for every `_PyJIT_LOWER_NONE` op."""
    TRANSFER_ROW = "transfer_row"
    INLINE_ONLY_PARAM = "inline_only_param"


UNLOWERED_OPS: dict[str, UnloweredReason] = {
    "frame.GeneratorReturn": UnloweredReason.TRANSFER_ROW,
    "frame.GeneratorReturnEmpty": UnloweredReason.TRANSFER_ROW,
    "frame.CompleteCall": UnloweredReason.TRANSFER_ROW,
    "frame.JitWarm": UnloweredReason.TRANSFER_ROW,
    "own.RetireFailedCall": UnloweredReason.INLINE_ONLY_PARAM,
    "own.RetireSources": UnloweredReason.INLINE_ONLY_PARAM,
    "frame.RotateHomes": UnloweredReason.INLINE_ONLY_PARAM,
}

# Immediate kinds whose 0 value is the canonical default (omitted in compact IR dumps).
OPTIONAL_ZERO_IMM_KINDS = frozenset((
    ImmediateKind.CLOSE_FLAGS,
    ImmediateKind.PHI_FLAGS,
    ImmediateKind.FLUSH_WINDOW,
    ImmediateKind.DRAIN_FLAGS,
))

# Single source of truth for non-CASE_INDEX immediate ops.
# Multi-case ops derive ImmediateKind.CASE_INDEX.
OP_IMM_KINDS: dict[str, ImmediateKind] = {
    "core.Const": ImmediateKind.CONSTANT_BITS,
    rop_layouts.LOAD_FIELD: ImmediateKind.FIELD_AT,
    rop_layouts.STORE_FIELD: ImmediateKind.FIELD_AT,
    rop_layouts.INIT_FIELD: ImmediateKind.FIELD_AT,
    "frame.LoadSlot": ImmediateKind.FIELD_AT,
    "frame.WriteSlot": ImmediateKind.FIELD_AT,
    "frame.LoadHdr": ImmediateKind.FIELD_AT,
    "frame.WriteHdr": ImmediateKind.FIELD_AT,
    "frame.InitHdr": ImmediateKind.FIELD_AT,
    "thread.Load": ImmediateKind.FIELD_AT,
    "thread.Write": ImmediateKind.FIELD_AT,
    "cache.Load": ImmediateKind.FIELD_AT,
    "cache.Store": ImmediateKind.FIELD_AT,
    "mem.Load8": ImmediateKind.BYTE_OFFSET,
    "mem.Load16": ImmediateKind.BYTE_OFFSET,
    "mem.Load32": ImmediateKind.BYTE_OFFSET,
    "mem.Load64": ImmediateKind.BYTE_OFFSET,
    "mem.Store8": ImmediateKind.BYTE_OFFSET,
    "mem.Store16": ImmediateKind.BYTE_OFFSET,
    "mem.Store32": ImmediateKind.BYTE_OFFSET,
    "mem.Store64": ImmediateKind.BYTE_OFFSET,
    "mem.Prefetch": ImmediateKind.BYTE_OFFSET,
    "tpl.Load": ImmediateKind.TEMPLATE_SLOT,
    "tpl.Store": ImmediateKind.TEMPLATE_SLOT,
    "own.Close": ImmediateKind.CLOSE_FLAGS,
    "own.DrainFence": ImmediateKind.DRAIN_FLAGS,
    "core.Phi": ImmediateKind.PHI_FLAGS,
    "trace.Flush": ImmediateKind.FLUSH_WINDOW,
    "core.Slot": ImmediateKind.STACK_SLOT_SIZE,
    FRAME_ALLOCATE: ImmediateKind.FRAME_SKIP,
    "trace.Arg": ImmediateKind.KERNEL_INDEX,
    "trace.Result": ImmediateKind.KERNEL_INDEX,
}


def op_namespace(name: str) -> OpNamespace:
    prefix, sep, _ = name.partition(".")
    if not sep:
        return OpNamespace.UNKNOWN
    return OP_NAMESPACE_BY_PREFIX.get(prefix, OpNamespace.UNKNOWN)


def op_imm_kind(name: str, cases: tuple[Rep, ...]) -> ImmediateKind:
    """Derive the canonical ImmediateKind for op `name` with `cases`."""
    has_cases = len(cases) > 1
    explicit = OP_IMM_KINDS.get(name)
    if has_cases and explicit is not None:
        raise ContractError(
            f"{name}: multi-case op cannot also declare explicit immediate {explicit.name}"
        )
    if has_cases:
        return ImmediateKind.CASE_INDEX
    return explicit if explicit is not None else ImmediateKind.NONE


class Aspect(enum.IntFlag):
    GUARD = 1 << 0
    RC = 1 << 1
    NEEDS_SNAP = 1 << 2
    HAS_IMM = 1 << 3
    CONCRETE_REP = 1 << 4
    DCE_ROOT = 1 << 5
    PINNED = 1 << 6
    METHOD_ONLY = 1 << 7
    METHOD_FORBIDDEN = 1 << 8
    KERNEL_FORBIDDEN = 1 << 9
    LINK_WRITER = 1 << 10
    INLINE_CASES = 1 << 11
    RESTARTABLE = 1 << 12
    COMMUTATIVE = 1 << 13


class ModeMask(enum.IntFlag):
    """Compilation modes where an op may legally appear (_PyJitModeMask)."""
    METHOD = 1 << 0
    TRACE = 1 << 1
    KERNEL = 1 << 2
    ALL = METHOD | TRACE | KERNEL


class StageMask(enum.IntFlag):
    """Pipeline stages where an op may legally appear (_PyJitStageMask)."""
    EXPANDED = 1 << 0
    OPTIMIZED = 1 << 1
    CODEGEN = 1 << 2
    ALL = EXPANDED | OPTIMIZED | CODEGEN


class VerifierFlag(enum.IntFlag):
    """Compact per-op structural verifier flags (_PyJitVerifierFlags)."""
    NONE = 0
    NO_LOWERING = 1 << 0
    REQUIRES_SNAP = 1 << 1
    REQUIRES_FRAME = 1 << 2
    TEST_ONLY = 1 << 3
    METHOD_ONLY = 1 << 4
    FIELD_OP = 1 << 5
    RAW_MEM = 1 << 6
    CONCRETE_REP = 1 << 7


FIELD_OP_DOMAIN: dict[str, FieldDomain] = {
    rop_layouts.LOAD_FIELD: FieldDomain.OBJ,
    rop_layouts.STORE_FIELD: FieldDomain.OBJ,
    rop_layouts.INIT_FIELD: FieldDomain.OBJ,
    "frame.LoadSlot": FieldDomain.FRAME_SLOT,
    "frame.WriteSlot": FieldDomain.FRAME_SLOT,
    "frame.LoadHdr": FieldDomain.FRAME_HDR,
    "frame.WriteHdr": FieldDomain.FRAME_HDR,
    "frame.InitHdr": FieldDomain.FRAME_HDR,
    "thread.Load": FieldDomain.THREAD,
    "thread.Write": FieldDomain.THREAD,
    "cache.Load": FieldDomain.CACHE,
    "cache.Store": FieldDomain.CACHE,
}
FIELD_LOAD_OPS = frozenset((
    rop_layouts.LOAD_FIELD, "frame.LoadSlot", "frame.LoadHdr",
    "thread.Load", "cache.Load",
))
FRAME_SLOT_FIELD_OPS = frozenset(("frame.LoadSlot", "frame.WriteSlot"))

MEM_OPS: dict[str, tuple[MemRole, MemKind, int]] = {
    rop_layouts.LOAD_FIELD: (MemRole.LOAD, MemKind.FIELD, 0),
    rop_layouts.STORE_FIELD: (MemRole.STORE, MemKind.FIELD, 0),
    rop_layouts.INIT_FIELD: (MemRole.INIT, MemKind.FIELD, 0),
    "frame.LoadSlot": (MemRole.LOAD, MemKind.FIELD, 0),
    "frame.WriteSlot": (MemRole.STORE, MemKind.FIELD, 0),
    "frame.LoadHdr": (MemRole.LOAD, MemKind.FIELD, 0),
    "frame.WriteHdr": (MemRole.STORE, MemKind.FIELD, 0),
    "frame.InitHdr": (MemRole.INIT, MemKind.FIELD, 0),
    "thread.Load": (MemRole.LOAD, MemKind.FIELD, 0),
    "thread.Write": (MemRole.STORE, MemKind.FIELD, 0),
    "cache.Load": (MemRole.LOAD, MemKind.FIELD, 0),
    "cache.Store": (MemRole.STORE, MemKind.FIELD, 0),
    "mem.Load8": (MemRole.LOAD, MemKind.RAW, 1),
    "mem.Load16": (MemRole.LOAD, MemKind.RAW, 2),
    "mem.Load32": (MemRole.LOAD, MemKind.RAW, 4),
    "mem.Load64": (MemRole.LOAD, MemKind.RAW, 8),
    "mem.Store8": (MemRole.STORE, MemKind.RAW, 1),
    "mem.Store16": (MemRole.STORE, MemKind.RAW, 2),
    "mem.Store32": (MemRole.STORE, MemKind.RAW, 4),
    "mem.Store64": (MemRole.STORE, MemKind.RAW, 8),
    "tpl.Load": (MemRole.LOAD, MemKind.TPL, 8),
    "tpl.Store": (MemRole.STORE, MemKind.TPL, 8),
}

RC_OPS = frozenset(("own.Dup", "own.Close"))
SNAP_OPS = frozenset(("core.Guard", "own.DrainFence", "trace.PollGuard",
                      "trace.Flush", "trace.Exit", "trace.Link"))
ALWAYS_IMM_OPS = frozenset(
    name for name, kind in OP_IMM_KINDS.items()
    if kind not in OPTIONAL_ZERO_IMM_KINDS
)
CONCRETE_REP_OPS = frozenset(("tpl.Load", "mem.Load64"))
DCE_ROOT_OPS = frozenset(("core.Guard", "own.DrainFence", "trace.Loop", "core.Phi",
                          "core.Thread", "core.Frame", "own.Dup",
                          "trace.Exit", "trace.Link", "mem.Prefetch"))
PINNED_OPS = frozenset(("core.Thread", "core.Frame"))
METHOD_ONLY_OPS = frozenset(("tpl.Load", "tpl.Store"))
METHOD_FORBIDDEN_OPS = frozenset(("trace.Loop", "core.Phi", "trace.Link",
                                  "trace.Flush", "trace.Exit", "trace.PollGuard",
                                  "trace.Arg", "trace.Result", "trace.Return"))
KERNEL_FORBIDDEN_OPS = frozenset(("core.Thread", "core.Frame",
                                  "own.DrainFence", "trace.PollGuard"))
LINK_WRITER_OPS = frozenset(("obj.TupleTrack",))
INLINE_CASES_OPS = frozenset(("frame.Unobserved", "fb.PolyShape",
                              "fb.PolyInstance", "fb.PolyMethod"))

# All 11 handwritten op-trait collections validated at generation time.
HANDWRITTEN_TRAIT_SETS: dict[str, frozenset[str]] = {
    "RC_OPS": RC_OPS,
    "SNAP_OPS": SNAP_OPS,
    "OP_IMM_KINDS": frozenset(OP_IMM_KINDS),
    "CONCRETE_REP_OPS": CONCRETE_REP_OPS,
    "DCE_ROOT_OPS": DCE_ROOT_OPS,
    "PINNED_OPS": PINNED_OPS,
    "METHOD_ONLY_OPS": METHOD_ONLY_OPS,
    "METHOD_FORBIDDEN_OPS": METHOD_FORBIDDEN_OPS,
    "KERNEL_FORBIDDEN_OPS": KERNEL_FORBIDDEN_OPS,
    "LINK_WRITER_OPS": LINK_WRITER_OPS,
    "INLINE_CASES_OPS": INLINE_CASES_OPS,
}


def op_aspects(name: str, cases: tuple[Rep, ...], effects: frozenset[Effect],
               test_only: bool, restartable: bool = False,
               commutative: bool = False,
               imm_kind: ImmediateKind | None = None) -> Aspect:
    bits = Aspect(0)
    has_cases = len(cases) > 1
    if imm_kind is None:
        imm_kind = op_imm_kind(name, cases)
    if name in ("core.Guard", "own.DrainFence") or has_cases:
        bits |= Aspect.GUARD
    if name in RC_OPS:
        bits |= Aspect.RC
    if name in SNAP_OPS or has_cases:
        bits |= Aspect.NEEDS_SNAP
    if imm_kind is not ImmediateKind.NONE:
        bits |= Aspect.HAS_IMM
    if name in CONCRETE_REP_OPS:
        bits |= Aspect.CONCRETE_REP
    if name in DCE_ROOT_OPS or has_cases or test_only or bool(effects - {Effect.reads}):
        bits |= Aspect.DCE_ROOT
    if name in PINNED_OPS:
        bits |= Aspect.PINNED
    if name in METHOD_ONLY_OPS:
        bits |= Aspect.METHOD_ONLY
    if name in METHOD_FORBIDDEN_OPS:
        bits |= Aspect.METHOD_FORBIDDEN
    if name in KERNEL_FORBIDDEN_OPS:
        bits |= Aspect.KERNEL_FORBIDDEN
    if name in LINK_WRITER_OPS:
        bits |= Aspect.LINK_WRITER
    if name in INLINE_CASES_OPS:
        bits |= Aspect.INLINE_CASES
    if restartable:
        bits |= Aspect.RESTARTABLE
    if commutative:
        bits |= Aspect.COMMUTATIVE
    return bits


def op_legality(name: str, lowering: Lowering, test_only: bool,
                mem_kind: MemKind, aspects: Aspect) -> tuple[ModeMask, StageMask, VerifierFlag]:
    """Compute (allowed_modes, allowed_stages, verifier_flags) for an op."""
    if test_only:
        modes = ModeMask.KERNEL
    elif Aspect.METHOD_ONLY in aspects:
        modes = ModeMask.METHOD
    else:
        modes = ModeMask.ALL
        if Aspect.METHOD_FORBIDDEN in aspects or lowering is Lowering.NONE:
            modes &= ~ModeMask.METHOD
        if Aspect.KERNEL_FORBIDDEN in aspects:
            modes &= ~ModeMask.KERNEL

    stages = StageMask.ALL if lowering is not Lowering.NONE else (
        StageMask.EXPANDED | StageMask.OPTIMIZED
    )

    vflags = VerifierFlag.NONE
    if lowering is Lowering.NONE:
        vflags |= VerifierFlag.NO_LOWERING
    if Aspect.NEEDS_SNAP in aspects:
        vflags |= VerifierFlag.REQUIRES_SNAP
    if Aspect.KERNEL_FORBIDDEN in aspects:
        vflags |= VerifierFlag.REQUIRES_FRAME
    if test_only:
        vflags |= VerifierFlag.TEST_ONLY
    if Aspect.METHOD_ONLY in aspects:
        vflags |= VerifierFlag.METHOD_ONLY
    if mem_kind is MemKind.FIELD:
        vflags |= VerifierFlag.FIELD_OP
    if mem_kind is MemKind.RAW:
        vflags |= VerifierFlag.RAW_MEM
    if Aspect.CONCRETE_REP in aspects:
        vflags |= VerifierFlag.CONCRETE_REP
    return modes, stages, vflags


EFFECT_BITS = {e: 1 << i for i, e in enumerate(Effect)}


@dataclass(frozen=True)
class TraceOp:
    """One op of the `trace` dialect or a built-in body op.  names: its
    operands' names, one per operand (a field op's index operand, which
    follows the object, has no entry: it is named `index`).  imm: the
    name of its immediate.  test_only: an op of the frameless kernel form
    that only tests compile.  cases: the payload reps of an op with cases
    (its immediate is the case it follows), else its one result."""
    name: str
    args: tuple[Rep, ...]
    names: tuple[str, ...]
    result: Rep
    effects: frozenset[Effect] = frozenset()
    test_only: bool = False
    imm: str | None = None
    cases: tuple[Rep, ...] = ()


A = Rep.ANY
# The built-in body ops that a trace may hold (rop_check.PRIMITIVES,
# rop_layouts); the others (frame.Use, own.Take, ...) lower away (jit.md 4.3).
# obj.AddressAt is the address n bytes into an object, which the fold of
# obj.InlineValues leaves (jit.md 4.4).
BUILTIN_OPS = (
    # Domain-typed field ops: operands are base, optional dynamic index (for
    # array fields), and value (for stores/inits); immediate is constant index
    # or -1 for scalar/member-address access.
    TraceOp(rop_layouts.LOAD_FIELD, (Rep.PTR,), ("obj",), A, frozenset({Effect.reads}), imm="at"),
    TraceOp(rop_layouts.STORE_FIELD, (Rep.PTR, A), ("obj", "value"), A,
            frozenset({Effect.writes}), imm="at"),
    TraceOp(rop_layouts.INIT_FIELD, (Rep.PTR, A), ("obj", "value"), Rep.NONE,
            frozenset({Effect.writes}), imm="at"),
    # Frame-slot domain (Frame.slots[] register file) & slot-base address
    TraceOp("frame.LoadSlot", (Rep.PTR,), ("frame",), Rep.WORD,
            frozenset({Effect.reads}), imm="slot"),
    TraceOp("frame.WriteSlot", (Rep.PTR, A), ("frame", "value"), A,
            frozenset({Effect.writes}), imm="slot"),
    TraceOp("frame.SlotAddr", (Rep.PTR,), ("frame",), Rep.PTR),
    # Frame-header domain (Frame.* non-slot header fields)
    TraceOp("frame.LoadHdr", (Rep.PTR,), ("obj",), A, frozenset({Effect.reads}), imm="at"),
    TraceOp("frame.WriteHdr", (Rep.PTR, A), ("obj", "value"), Rep.NONE,
            frozenset({Effect.writes}), imm="at"),
    TraceOp("frame.InitHdr", (Rep.PTR, A), ("obj", "value"), Rep.NONE,
            frozenset({Effect.writes}), imm="at"),
    # Thread / Interp execution-state domain
    TraceOp("thread.Load", (Rep.PTR,), ("obj",), A, frozenset({Effect.reads}), imm="at"),
    TraceOp("thread.Write", (Rep.PTR, A), ("obj", "value"), Rep.NONE,
            frozenset({Effect.writes}), imm="at"),
    # Inline-cache / feedback / recipe domain
    TraceOp("cache.Load", (Rep.PTR,), ("obj",), A, frozenset({Effect.reads}), imm="at"),
    TraceOp("cache.Store", (Rep.PTR, A), ("obj", "value"), Rep.NONE,
            frozenset({Effect.writes}), imm="at"),
    # Raw typed memory accesses: base pointer + signed byte offset
    TraceOp("mem.Load8", (Rep.PTR,), ("base",), Rep.I64, frozenset({Effect.reads}), imm="offset"),
    TraceOp("mem.Load16", (Rep.PTR,), ("base",), Rep.I64, frozenset({Effect.reads}), imm="offset"),
    TraceOp("mem.Load32", (Rep.PTR,), ("base",), Rep.I64, frozenset({Effect.reads}), imm="offset"),
    TraceOp("mem.Load64", (Rep.PTR,), ("base",), A, frozenset({Effect.reads}), imm="offset"),
    TraceOp("mem.Store8", (Rep.PTR, Rep.I64), ("base", "value"), Rep.NONE,
            frozenset({Effect.writes}), imm="offset"),
    TraceOp("mem.Store16", (Rep.PTR, Rep.I64), ("base", "value"), Rep.NONE,
            frozenset({Effect.writes}), imm="offset"),
    TraceOp("mem.Store32", (Rep.PTR, Rep.I64), ("base", "value"), Rep.NONE,
            frozenset({Effect.writes}), imm="offset"),
    TraceOp("mem.Store64", (Rep.PTR, A), ("base", "value"), Rep.NONE,
            frozenset({Effect.writes}), imm="offset"),
    TraceOp("mem.Prefetch", (Rep.PTR,), ("base",), Rep.NONE, imm="offset"),
    TraceOp("obj.AddressAt", (Rep.PTR, A), ("obj", "offset"), Rep.PTR),
    TraceOp("own.Dup", (Rep.WORD,), ("value",), Rep.WORD),
    TraceOp("own.Close", (Rep.WORD,), ("value",), Rep.NONE, frozenset({Effect.releases})),
    TraceOp("own.DrainFence", (), (), Rep.NONE, frozenset({Effect.reads}), imm="flags"),
    # A frame of n slots on the thread's arena (rop_check.FRAME_ALLOCATE),
    # whose room a dominating frame.Space proved: no failure.  `skip` is the
    # optional leading slot-zeroing skip count hint for inline lowering.
    TraceOp(FRAME_ALLOCATE, (Rep.PTR, Rep.I64), ("thread", "nslots"), Rep.PTR,
            frozenset({Effect.writes}), imm="skip"),
    *(TraceOp(name, (A, A), ("a", "b"), A) for name in rop_layouts.ARITH),
    *(TraceOp(name, (A, A), ("a", "b"), Rep.BOOL) for name in sorted(rop_layouts.COMPARES)),
)

# All domain field ops: their instruction names a field (`field`) matching
# their declared FieldDomain, and may take an index operand.
FIELD_OPS = frozenset(FIELD_OP_DOMAIN)

# Tier-neutral core SSA ops shared by Method-JIT and Trace-JIT.
CORE_OPS = (
    TraceOp("core.Const", (), (), A, imm="value"),
    TraceOp("core.Thread", (), (), Rep.PTR),
    TraceOp("core.Frame", (), (), Rep.PTR),
    TraceOp("core.Guard", (Rep.BOOL,), ("cond",), Rep.NONE),
    TraceOp("core.Phi", (A, A), ("entry", "back"), A, imm="not_nan"),
    TraceOp("core.CStackOk", (), (), Rep.BOOL),
    # Rejoining cold helper: when cond is false, calls int (*fn)(void *arg) out-of-line
    # preserving all live registers, returning true iff cond was true or fn(arg) == 0.
    TraceOp("core.ColdCallIfFalse", (Rep.BOOL, Rep.PTR, Rep.PTR), ("cond", "arg", "fn"),
            Rep.BOOL, frozenset({Effect.writes, Effect.allocates})),
    # size bytes of the machine frame, zeroed here: a struct that a row's C
    # function reads or writes (the module docstring)
    TraceOp("core.Slot", (), (), Rep.PTR, imm="size"),
)

# Method-JIT cross-block stack spill slots at spill_base_off + 8 * slot.
TPL_OPS = (
    TraceOp("tpl.Load", (), (), A, frozenset({Effect.reads}), imm="slot"),
    TraceOp("tpl.Store", (A,), ("value",), Rep.NONE, frozenset({Effect.writes}), imm="slot"),
)

# Trace-tier ops (loop structure, exits, flushes, links) and frameless kernel
# harness ops (Arg, Result, Return).
TRACE_OPS = (
    TraceOp("trace.Loop", (), (), Rep.NONE),
    TraceOp("trace.PollGuard", (), (), Rep.NONE, frozenset({Effect.polls})),
    TraceOp("trace.Exit", (), (), Rep.NONE),
    # window (_PyTraceFlushKind): 0 stores every frame's dirty homes, 1 only
    # those of a FRAME row's call window, 2 only the innermost frame's,
    # before its retirement
    TraceOp("trace.Flush", (), (), Rep.NONE, frozenset({Effect.writes}), imm="window"),
    TraceOp("trace.Link", (), (), Rep.NONE),
    TraceOp("trace.Arg", (), (), A, test_only=True, imm="index"),
    TraceOp("trace.Result", (A,), ("value",), Rep.NONE, test_only=True, imm="index"),
    TraceOp("trace.Return", (), (), Rep.NONE, test_only=True),
)

# Kernel-only test harness ops placed at the tail of _PyJitOpId.
TEST_OPS = (
    TraceOp("test.Args7", (Rep.I64,) * 7, tuple(f"a{k}" for k in range(7)), Rep.I64,
            test_only=True),
    TraceOp("test.Args8", (Rep.I64,) * 8, tuple(f"a{k}" for k in range(8)), Rep.I64,
            test_only=True),
    TraceOp("test.Mixed", (Rep.I64, Rep.F64, *(Rep.I64,) * 6),
            ("a0", "x", *(f"a{k}" for k in range(1, 7))), Rep.F64, test_only=True),
    TraceOp("test.Structs", (Rep.PTR, Rep.PTR, *(Rep.I64,) * 6),
            ("pair", "quad", *(f"a{k}" for k in range(6))), Rep.I64, test_only=True),
    TraceOp("test.BoolDirty", (Rep.I64,), ("a",), Rep.BOOL, test_only=True),
    TraceOp("test.BoolCases", (Rep.I64,), ("a",), Rep.NONE, test_only=True,
            cases=(Rep.NONE, Rep.NONE)),
    TraceOp("test.Dishonest", (Rep.I64,), ("a",), Rep.I64, test_only=True),
)

# What the trace ops' contracts say beyond their effects: trace.Flush
# stores the dirty homes (jit.md 6.5); own.Close takes its operand's owner
TRACE_WRITES = {"trace.Flush": ("Frame.slots",),
                FRAME_ALLOCATE: ("Thread.datastack_top", "Thread.datastack_limit")}
TRACE_SPENDS = {"own.Close": 1}
PURE_BUILTINS = frozenset((*rop_layouts.ARITH, *rop_layouts.COMPARES,
                           "obj.AddressAt", "frame.SlotAddr"))


def type_rep(t: Type, ctype: str | None) -> Rep:
    """The machine form of a value of logical type t whose C type is ctype"""
    if isinstance(t, WrapType):
        return type_rep(t.arg, ctype)
    if isinstance(t, ScalarType):
        if t.scalar is Scalar.Scaled51:
            return Rep.SCALED
        if t.scalar is Scalar.Size:
            return Rep.SIZE
        if t.scalar is Scalar.F64:
            return Rep.F64
        if t.scalar is Scalar.Bool:
            return Rep.BOOL
        return Rep.I64
    if ctype in ("PyValue", "PyValueBorrow"):
        return Rep.WORD
    if ctype is None:
        raise Unsupported(f"no C type for {t}")
    if ctype.endswith("*"):
        return Rep.PTR
    if ctype == "double":
        return Rep.F64
    if ctype == "bool":
        return Rep.BOOL
    if ctype in INTEGERS:
        return Rep.I64
    raise Unsupported(f"a struct operand ({ctype})")


def op_id(name: str) -> str:
    return "_PyJIT_OP_" + name.replace(".", "_")


def field_id(layout: str, field: str) -> str:
    return f"_PyJIT_FIELD_{layout}_{field}"


@dataclass(frozen=True)
class BuiltinCall:
    """The C function that a built-in body op is called as: its symbol, the
    C types of its operands and of its result.  conv: the convention whose
    outcomes select its cases, for an op with cases (a test op's)"""
    name: str
    symbol: str
    ctypes: tuple[str, ...]
    ret: str
    conv: str | None = None
    scope: str = "0"        # its honesty scope (call_scope)


# The built-in ops lowered to a call: the interpreter's statement of the op
# (rop_cgen.call_expr), with the same C function; and the test externs
I64 = "int64_t"
BUILTIN_CALLS = {
    FRAME_ALLOCATE: BuiltinCall(FRAME_ALLOCATE, "_PyThreadState_PushFrameUnchecked",
                                ("PyThreadState *", "int64_t"), "_PyInterpreterFrame *"),
    "test.Args7": BuiltinCall("test.Args7", "_PyTraceTest_Args7", (I64,) * 7, I64),
    "test.Args8": BuiltinCall("test.Args8", "_PyTraceTest_Args8", (I64,) * 8, I64),
    "test.Mixed": BuiltinCall("test.Mixed", "_PyTraceTest_Mixed",
                              (I64, "double", *(I64,) * 6), "double"),
    "test.Structs": BuiltinCall("test.Structs", "_PyTraceTest_Structs",
                                ("_PyTraceTestPair", "_PyTraceTestQuad", *(I64,) * 6), I64),
    "test.BoolDirty": BuiltinCall("test.BoolDirty", "_PyTraceTest_BoolDirty",
                                  (I64,), "bool"),
    "test.BoolCases": BuiltinCall("test.BoolCases", "_PyTraceTest_BoolDirty",
                                  (I64,), "bool", "bool_cases"),
    # Allocates when a is not 0, under a scope that forbids it
    "test.Dishonest": BuiltinCall("test.Dishonest", "_PyTraceTest_Dishonest",
                                  (I64,), I64, scope="_PyTRACE_SCOPED | _PyHonesty_ALLOC"),
}


# The structs a call takes by value in registers: their C members, each a
# word, in order.  A struct over two words (a recipe) is passed in memory,
# whatever its members.
BY_VALUE = {
    "_PyTraceTestPair": (("i", "int64_t"), ("x", "double")),
    "_PyTraceTestQuad": (("w[0]", "int64_t"), ("w[1]", "int64_t"), ("w[2]", "int64_t"),
                         ("w[3]", "int64_t")),
}

# The structs a C function returns: their members, a word each, in order.
# Two words come back in registers; three are a memory result.
RESULT_STRUCTS = {
    "_PyStatusValue": (("status", "int"), ("value", "PyValue")),
    "_PyRopCaseDouble": (("index", "int64_t"), ("payload", "double")),
    "_PyRopCaseInt": (("index", "int64_t"), ("payload", "int64_t")),
    "_PyRopItems": (("items", "const PyValue *"), ("hold", "PyValue"), ("count", "Py_ssize_t")),
}

# The C types of scalars in call signatures: (kind, width, signed); a
# PyValue is a struct of one word
C_SCALARS = {
    **{t: ("INT", 8, True) for t in ("int64_t", "Py_ssize_t", "intptr_t", "ssize_t")},
    **{t: ("INT", 8, False) for t in ("uint64_t", "size_t", "uintptr_t", "PyValue",
                                      "PyValueBorrow")},
    **{t: ("INT", 4, True) for t in ("int", "int32_t")},
    **{t: ("INT", 4, False) for t in ("uint32_t", "unsigned int")},
    "int16_t": ("INT", 2, True), "uint16_t": ("INT", 2, False),
    "int8_t": ("INT", 1, True), "uint8_t": ("INT", 1, False), "bool": ("INT", 1, False),
    "double": ("F64", 8, True),
}


def scalar_shape(ctype: str) -> tuple[str, int, bool]:
    """A C scalar's (kind, width, signed)"""
    if ctype.endswith("*"):
        return ("PTR", 8, False)
    if ctype not in C_SCALARS:
        raise Unsupported(f"no C call class for {ctype}")
    return C_SCALARS[ctype]


def c_scalar(ctype: str, structs: frozenset[str] = frozenset()) -> str:
    """A C type's _PyTraceCScalar, as C; structs: the recipe types, passed
    by value in memory"""
    if ctype in BY_VALUE:
        members = BY_VALUE[ctype]
        f64 = sum(1 << k for k, (_, t) in enumerate(members) if t == "double")
        return f"_PyTRACE_CS_AGG(sizeof({ctype}), {f64:#x})"
    if ctype in structs:
        return f"_PyTRACE_CS_AGG(sizeof({ctype}), 0)"
    kind, width, signed = scalar_shape(ctype)
    if kind == "PTR":
        return "_PyTRACE_CS_PTR"
    if kind == "F64":
        return "_PyTRACE_CS_F64"
    return f"_PyTRACE_CS_INT({width}, {int(signed)})"


# _PyTRACE_MAX_C_ARGS
MAX_C_ARGS = 8


def result_ctypes(ret: str) -> list[str]:
    """The C types of a C result's words: none for void, a struct's members"""
    if ret == "void":
        return []
    if ret in RESULT_STRUCTS:
        return [t for _, t in RESULT_STRUCTS[ret]]
    scalar_shape(ret)
    return [ret]


def csig_text(params: list[str], ret: str, structs: frozenset[str] = frozenset()) -> str:
    """The _PyTraceCSig of a C function, as C: its parameters' types and
    its result's words"""
    if len(params) > MAX_C_ARGS:
        raise Unsupported(f"{len(params)} C arguments, over {MAX_C_ARGS}")
    res = ", ".join(c_scalar(t) for t in result_ctypes(ret)) or "{0}"
    args = ", ".join(c_scalar(t, structs) for t in params) or "{0}"
    return f"{{{len(params)}, {len(result_ctypes(ret))}, {{{res}}}, {{{args}}}}}"


def by_value_checks(recipes: set[str]) -> list[str]:
    """Static asserts of the structs that calls pass and return by value:
    each word of a struct in registers is its member, a recipe is passed in
    memory (over two words, whole words), and a result struct's members are
    its words, in order"""
    lines = []
    for ctype, members in (*BY_VALUE.items(), *RESULT_STRUCTS.items()):
        lines.append(f"static_assert(sizeof({ctype}) == {8 * len(members)}, "
                     f"\"{ctype}: not {len(members)} words\");")
        for k, (m, t) in enumerate(members):
            lines.append(f"static_assert(offsetof({ctype}, {m}) == {8 * k}, "
                         f"\"{ctype}.{m}: not word {k}\");")
    for ctype in sorted(recipes):
        lines.append(f"static_assert(sizeof({ctype}) > 16 && sizeof({ctype}) % 8 == 0, "
                     f"\"{ctype}: not passed in memory as whole words\");")
    return lines


class Part(enum.IntEnum):
    """A word of what a call leaves (_PyTRACE_PART_*): its result
    registers, the words of its result area (an out parameter's or a memory
    result's), and the address of its IR out slot"""
    R0 = 0
    R1 = 1
    M0 = 2
    M1 = 3
    M2 = 4
    SLOT = 5
    NONE = 0xFF


@dataclass(frozen=True)
class OutcomeTest:
    """test (_PyTRACE_CT_*) of part at width"""
    test: str
    part: Part
    width: int
    signed: bool


@dataclass(frozen=True)
class Outcome:
    """A case's tests, which hold together exactly when the call took it,
    and the part that is its payload, extended from width"""
    tests: tuple[OutcomeTest, ...]
    payload: Part
    width: int = 0
    signed: bool = False


class OutKind(enum.Enum):
    """Where a C function's out parameter points (_PyTRACE_OUT_*)"""
    NONE = 0
    SLOT = 1        # the op's IR out slot, its last operand
    AREA = 2        # the call's result area


def part_shape(results: list[str], part: Part) -> tuple[int, bool]:
    if part in (Part.R0, Part.R1):
        _, width, signed = scalar_shape(results[part])
        return width, signed
    return 8, False


def outcome_test(results: list[str], test: str, part: Part) -> OutcomeTest:
    return OutcomeTest(test, part, *part_shape(results, part))


def outcome(results: list[str], tests: list[OutcomeTest], payload: Part) -> Outcome:
    if payload is Part.NONE:
        return Outcome(tuple(tests), payload)
    return Outcome(tuple(tests), payload, *part_shape(results, payload))


def builtin_outcomes(call: BuiltinCall) -> tuple[Outcome, ...]:
    results = result_ctypes(call.ret)
    if call.conv is None:
        return (outcome(results, [], Part.R0 if results else Part.NONE),)
    conv = CONVENTIONS[call.conv]
    if conv.indexed:
        return tuple(outcome(results, [outcome_test(results, "INDEX", Part.R0)], Part.R1)
                     for _ in range(2))
    return tuple(outcome(results, [outcome_test(results, o.test.name.upper(), Part.R0)],
                         Part.NONE) for o in conv.outcomes)


@dataclass(frozen=True)
class RowCall:
    """A row's call: its operand reps and C types, the payload rep of each
    case (NONE for a case without a payload word), and the cases whose
    payload is an owner (bit i: case i).  structs: bit i, operand i is a
    struct (a recipe) that the trace holds in a slot and the call passes by
    value; slot: the C type of the IR out slot, the op's last operand, that
    the C function's out parameter writes, or None; second: the case whose
    second payload word the slot holds, or -1; held: the case that is a span
    holding its container, or -1.  ret: the C result type; out: the type the
    out parameter points to, or None; outcomes: each case's tests and
    payload, the held case last."""
    x: Extern
    args: tuple[Rep, ...]
    ctypes: tuple[str, ...]
    cases: tuple[Rep, ...]
    owned: int
    structs: int = 0
    slot: str | None = None
    second: int = -1
    held: int = -1
    ret: str = "void"
    out: str | None = None
    outcomes: tuple[Outcome, ...] = ()

    @property
    def out_kind(self) -> OutKind:
        if self.slot is not None:
            return OutKind.SLOT
        return OutKind.AREA if self.out is not None else OutKind.NONE


def wired_params(x: Extern):
    """The row's parameters that a C call passes (a token and a ticket have
    no C value)"""
    for p in x.params:
        t = p.type
        if isinstance(t, HandleType) and t.handle in TOKENS:
            continue
        if isinstance(t, SchemaType) and t.ctor is SchemaCtor.Ticket:
            continue
        yield p


def payload_words(payload: tuple[CSource, ...]) -> list[CSource]:
    return [s for s in payload if s not in (CSource.exception, CSource.token)]


def is_owner(t: Type) -> bool:
    return isinstance(t, HandleType) and t.handle is Handle.O


def struct_layout(t: Type, program: Program) -> Layout | None:
    """The layout of a value that the trace holds in a slot: a Recipe<S>'s"""
    if isinstance(t, SchemaType) and t.ctor is SchemaCtor.Recipe:
        return program.layouts.of_schema_type(t)
    return None


def case_words(case) -> list:
    """A case's parameters that are payload words (a token, a ticket and a
    pending exception are none)"""
    return [p for p in case.params
            if not (isinstance(p.type, HandleType) and p.type.handle in TOKENS)
            and not (isinstance(p.type, SchemaType) and p.type.ctor is SchemaCtor.Ticket)]


def held_case(call: RowCall) -> tuple[int, int]:
    """The case of a span that holds its container and the span's case it
    stands for, or (0, 0)"""
    if call.held >= 0:
        return len(call.cases) - 1, call.held
    if not isinstance(call.x.result, Cases) and call.x.result.type == SPAN_O:
        return 1, 0
    return 0, 0


def outcome_of(conv, result: Cases, i: int):
    """The convention's outcome of case i: the one that names it, else the
    one at its position"""
    name = result.cases[i].name
    return next((o for o in conv.outcomes if o.case == name), conv.outcomes[i])


# Where a payload word that the convention names comes from: the out
# parameter's is the slot's address (a struct) or the area's first word
PAYLOAD_PART = {CSource.result: Part.R0, CSource.value: Part.R1}


def row_outcomes(x: Extern, conv, ret: str, cases: list[Rep], struct_out: bool,
                 held: int) -> tuple[Outcome, ...]:
    """Each case's outcome, from the convention's records: the subject is
    the result's first word (a status_value's status), and a span's case
    tests the hold word of the items, which the held case after the declared
    ones gives"""
    results = result_ctypes(ret)
    out_part = Part.SLOT if struct_out else Part.M0

    def source(s: CSource) -> Part:
        if s is CSource.out:
            return out_part
        if s not in PAYLOAD_PART:
            raise Unsupported(f"a payload from {s.name}")
        return PAYLOAD_PART[s]

    if conv.indexed:
        payload = Part.R1 if ret in RESULT_STRUCTS else out_part
        index = [outcome_test(results, "INDEX", Part.R0)]
        return tuple(outcome(results, index, payload if c.params else Part.NONE)
                     for c in x.result.cases)
    if not isinstance(x.result, Cases):
        if x.result.type == SPAN_O:
            return (outcome(results, [outcome_test(results, "NULL", Part.M1)], Part.M0),
                    outcome(results, [outcome_test(results, "NONNULL", Part.M1)], Part.M1))
        o = conv.outcomes[0]
        words = payload_words(o.payload)
        payload = source(words[0]) if words and cases[0] is not Rep.NONE else Part.NONE
        return (outcome(results, [], payload),)
    out: list[Outcome] = []
    held_outcome = None
    for i in range(len(x.result.cases)):
        o = outcome_of(conv, x.result, i)
        tests = [] if o.test is CTest.always else [
            outcome_test(results, o.test.name.upper(), Part.R0)]
        words = payload_words(o.payload)
        payload = source(words[0]) if words and cases[i] is not Rep.NONE else Part.NONE
        if i == held:
            held_outcome = outcome(results, tests + [outcome_test(results, "NONNULL", Part.M1)],
                                   Part.M1)
            tests = tests + [outcome_test(results, "NULL", Part.M1)]
        out.append(outcome(results, tests, payload))
    if held_outcome is not None:
        out.append(held_outcome)
    return tuple(out)


def row_call(x: Extern, program: Program) -> RowCall:
    """The descriptor of row x's call, or raises Unsupported"""
    if x.c is None:
        raise Unsupported("no C body")
    conv = CONVENTIONS[x.c.convention]
    if conv.transfer:
        raise Unsupported("a transfer row")
    ret, ctypes = c_signature(x, program.layouts)
    params = list(wired_params(x))
    args: list[Rep] = []
    structs = 0
    slot: list[str] = []
    ci = 0
    for p in params:
        if value_span(p.type) is not None:
            args.extend((Rep.PTR, Rep.SIZE))
            ci += 2
        elif struct_layout(p.type, program) is not None:
            structs |= 1 << ci
            slot.append(ctypes[ci])
            args.append(Rep.PTR)
            ci += 1
        else:
            args.append(type_rep(p.type, ctypes[ci]))
            ci += 1
    out: list[str] = []

    def payload_rep(t: Type) -> Rep:
        lay = struct_layout(t, program)
        if lay is not None:
            out.append(lay.ctype)
            return Rep.PTR
        return type_rep(t, c_type(t, program.layouts))

    cases: list[Rep] = []
    owned = 0
    second = held = -1
    if isinstance(x.result, Cases):
        for i, case in enumerate(x.result.cases):
            words = case_words(case) if not conv.indexed else case.params
            if not conv.indexed and len(payload_words(outcome_of(conv, x.result, i).payload)) \
                    != len(words):
                raise Unsupported(f"case {case.name}: its payload words are not its outcome's")
            if len(words) > 2 or (len(words) == 2 and (conv.indexed or second >= 0)):
                raise Unsupported("two payload words")
            if words and is_owner(words[0].type):
                owned |= 1 << i
            if not words:
                cases.append(Rep.NONE)
            elif words[0].type == SPAN_O:
                cases.append(Rep.PTR)
                held = i
            else:
                cases.append(payload_rep(words[0].type))
            if len(words) == 2:
                if struct_layout(words[1].type, program) is not None:
                    raise Unsupported("a struct as a second payload word")
                type_rep(words[1].type, c_type(words[1].type, program.layouts))
                second = i
                out.append("uint64_t")
        if held >= 0:
            # The span that holds its container
            owned |= 1 << len(cases)
            cases.append(Rep.WORD)
    elif conv.returns is CReturn.void:
        cases.append(Rep.NONE)
    elif x.result.type == SPAN_O:
        # A span of owners (_PyRopItems): its items, borrowed from the
        # container, when it holds nothing; a span that holds its container
        # (a count of it, or a staged copy) is a second case with the hold
        cases += [Rep.PTR, Rep.WORD]
        owned = 0b10
    else:
        rt = x.result.type
        owned = int(is_owner(rt))
        # A Unit, or an Err token of a row called for its effect, is no value
        cases.append(Rep.NONE if (isinstance(rt, ScalarType) and rt.scalar is Scalar.Unit)
                     or ret == "void"
                     else type_rep(rt, ret))
    if len(set(out)) > 1 or len(set(slot + [o for o in out if o != "uint64_t"])) > 1:
        raise Unsupported("structs of two types, or a struct and a second payload word")
    pointee = ctypes[-1][:-1].strip() if len(ctypes) > ci else None
    if pointee is not None and not out and pointee not in RESULT_STRUCTS:
        # A word that the area holds for the call
        scalar_shape(pointee)
    struct_out = bool(out) and out[0] != "uint64_t"
    outcomes = row_outcomes(x, conv, ret, cases, struct_out, held)
    return RowCall(x, tuple(args), tuple(ctypes[:ci]), tuple(cases), owned,
                   structs, out[0] if out else None, second, held, ret, pointee, outcomes)


def call_symbol(call: RowCall | BuiltinCall) -> str:
    return call.symbol if isinstance(call, BuiltinCall) else call.x.c.symbol


def call_csig(call: RowCall | BuiltinCall) -> str:
    """The _PyTraceCSig of the C function a call calls: its own signature"""
    if isinstance(call, BuiltinCall):
        return csig_text(list(call.ctypes), call.ret)
    params = list(call.ctypes) + ([f"{call.out} *"] if call.out is not None else [])
    structs = frozenset(c for k, c in enumerate(call.ctypes) if call.structs & (1 << k))
    return csig_text(params, call.ret, structs)


def call_scope(call: RowCall | BuiltinCall) -> str:
    """The honesty scope that a trace sets around the call in an assert
    build (pycore_honesty.h), as C: _PyTRACE_SCOPED with the events the
    extern's effects forbid, or 0 for a call with no scope (a constant, a
    transfer, a built-in but trace.TestDishonest)"""
    if isinstance(call, BuiltinCall):
        return call.scope
    if call.x.kind is RowKind.constant:
        return "0"
    forbid = honesty_forbid(call.x)
    return "0" if forbid is None else f"_PyTRACE_SCOPED | {forbid}"


def area_size(call: RowCall | BuiltinCall) -> str:
    """The bytes of the result area that a call uses, as C"""
    if isinstance(call, RowCall) and call.out_kind is OutKind.AREA:
        return f"sizeof({call.out})"
    if call.ret in RESULT_STRUCTS and len(RESULT_STRUCTS[call.ret]) > 2:
        return f"sizeof({call.ret})"
    return "0"


def word_c(ctype: str, expr: str) -> str:
    """A word from a C value"""
    if ctype in ("PyValue", "PyValueBorrow"):
        return f"(uint64_t)({expr}).bits"
    if ctype == "double":
        return f"_PyTrace_DoubleBits({expr})"
    if ctype.endswith("*"):
        return f"(uint64_t)(uintptr_t)({expr})"
    if ctype not in INTEGERS:
        raise Unsupported(f"a struct word ({ctype})")
    return f"(uint64_t)({expr})"


def operand_c(ctype: str, k: int, is_struct: bool) -> str:
    """The C argument of operand k, from the word args[k]"""
    word = f"args[{k}]"
    if is_struct or ctype in BY_VALUE:
        # A struct by value, from the slot whose address the word is
        return f"*(const {ctype} *)(uintptr_t){word}"
    if ctype in ("PyValue", "PyValueBorrow"):
        return f"({ctype}){{{word}}}"
    if ctype == "double":
        return f"_PyTrace_BitsDouble({word})"
    if ctype.endswith("*"):
        return f"({ctype})(uintptr_t){word}"
    return f"({ctype}){word}"


def adapter_lines(call: RowCall | BuiltinCall, index: int, program: Program) -> list[str]:
    """The evaluation adapter of call `index`: the operand words to the C
    function's arguments, the call under its prototype, and the parts it
    leaves (the module docstring)"""
    if isinstance(call, BuiltinCall):
        operands = [operand_c(c, k, False) for k, c in enumerate(call.ctypes)]
        symbol, ret, constant = call.symbol, call.ret, False
    else:
        operands = [operand_c(c, k, bool(call.structs & (1 << k)))
                    for k, c in enumerate(call.ctypes)]
        symbol, ret = call.x.c.symbol, call.ret
        constant = call.x.kind is RowKind.constant
    lines = ["static void", f"_PyTraceEval_{index}(const uint64_t *args, uint64_t *parts)", "{"]
    if isinstance(call, RowCall) and call.out_kind is OutKind.SLOT:
        n = len(call.ctypes)
        lines.append(f"    parts[_PyTRACE_PART_SLOT] = args[{n}];")
        operands.append(f"({call.out} *)(uintptr_t)args[{n}]")
    elif isinstance(call, RowCall) and call.out_kind is OutKind.AREA:
        lines.append(f"    static_assert(sizeof({call.out}) <= 3 * sizeof(uint64_t), "
                     f"\"{call.out}: over the result area\");")
        operands.append(f"({call.out} *)&parts[_PyTRACE_PART_M0]")
    call_text = f"(({ret})({symbol}))" if constant else f"{symbol}({', '.join(operands)})"
    if isinstance(call, RowCall) and not constant:
        call_text = scoped_call(call.x, call_text)
    results = result_ctypes(ret)
    if not results:
        lines += [f"    {call_text};", "}"]
        return lines
    lines.append(f"    {ret} r = {call_text};")
    if ret in RESULT_STRUCTS and len(results) > 2:
        lines.append("    memcpy(&parts[_PyTRACE_PART_M0], &r, sizeof(r));")
    elif ret in RESULT_STRUCTS:
        for k, (m, t) in enumerate(RESULT_STRUCTS[ret]):
            lines.append(f"    parts[{k}] = {word_c(t, f'r.{m}')};")
    else:
        lines.append(f"    parts[_PyTRACE_PART_R0] = {word_c(ret, 'r')};")
    lines.append("}")
    return lines


def outcomes_text(outcomes: tuple[Outcome, ...]) -> str:
    """An op's _PyTraceCOutcome array, as C"""
    def test(t: OutcomeTest) -> str:
        return f"{{_PyTRACE_CT_{t.test}, {int(t.part)}, {t.width}, {int(t.signed)}}}"

    items = []
    for o in outcomes:
        tests = ", ".join(test(t) for t in o.tests) or "{0}"
        items.append(f"{{{len(o.tests)}, {{{tests}}}, {int(o.payload)}, {o.width}, "
                     f"{int(o.signed)}}}")
    return "{" + ", ".join(items) + "}"


# A row's span of owners (Span<O>, C _PyRopItems)
SPAN_O = WrapType(Wrap.Span, HandleType(Handle.O))

# The writes of every field: a bare `writes`, or `runs_python`
ALL_FIELDS = None


class Reentry(enum.Enum):
    """What a call may do to a trace's state, from its declared effects
    (_PyJitReentry; pyjit/design/externs-and-call-backend.md 5.2), in
    increasing order: the log compiler materializes by it alone."""
    NONE = 0        # pure, reads, writes, allocates, raises, releases(nodrain)
    FRAME = 1       # reads the call's operands through the frame (an Args)
    DRAINS = 2      # a release whose finalizers are queued: a queue test after
    PYTHON = 3      # runs Python, polls or switches frames


def reentry_class(effects: frozenset[Effect], frame_args: bool, nodrain: bool) -> Reentry:
    """The highest class that a row's declarations give it.  A frame
    reader that also releases would need both materializations; no row
    declares one."""
    if effects & {Effect.runs_python, Effect.polls, Effect.switches_frame}:
        return Reentry.PYTHON
    drains = Effect.releases in effects and not nodrain
    if frame_args and drains:
        raise ValueError("a row that reads the frame and releases")
    if drains:
        return Reentry.DRAINS
    if frame_args:
        return Reentry.FRAME
    return Reentry.NONE


@dataclass(frozen=True)
class Entry:
    """One op of the table"""
    name: str
    args: tuple[Rep, ...]
    names: tuple[str, ...]      # one per operand (a field op's index operand has none)
    imm: str | None             # the name of its immediate, if it has one
    cases: tuple[Rep, ...]      # one: the result; more: the payload of each case
    effects: frozenset[Effect]
    lowering: Lowering
    test_only: bool = False
    callee: int | None = None   # the index of its call (its adapter)
    csig: str = "{0}"           # its C function's _PyTraceCSig, as C (call_csig)
    outcomes: tuple = ()        # each case's Outcome
    out_kind: OutKind = OutKind.NONE
    area: str = "0"             # the bytes of the result area it uses, as C
    scope: str = "0"            # its call's honesty scope, as C (call_scope)
    owned: int = 0              # bit i: case i's payload is an owner
    # The fields it writes, by their index in `fields`, or ALL_FIELDS.  A
    # field op writes its instruction's field, which the table leaves out.
    writes: frozenset[int] | None = frozenset()
    spends: int = 0             # bit i: it takes the owner of operand i
    fresh: bool = False         # case 0's payload is a new object (obj.Allocate)
    tests: tuple = ()           # its declared test facts (test_facts)
    tests_decide: bool = False  # the facts decide it: `test(...) decides`
    # Its `sufficient(...)` sets (sufficient_facts): (the set's index, the
    # operand's index, the facts of that operand)
    sufficient: tuple[tuple[int, int, frozenset[Fact]], ...] = ()
    # `decides` after its last set: the row is true exactly when one holds
    sufficient_decides: bool = False
    # `commutative`: the order of its two operands does not matter
    commutative: bool = False
    # `restartable`: internal backing-storage mutation only (leaves observable
    # state unchanged with no exception on failure)
    restartable: bool = False
    requires: tuple = ()        # its required facts of operands (row_requires)
    # Its required facts of the values in homes it takes by address
    # (row_requires), which pass 7 proves of what the slot holds
    home_requires: tuple = ()
    # Its required facts that no value's facts state: relational, heap and
    # context facts, each carried by a witness, the check that establishes
    # it (fact texts, in declaration order: the template's witnesses)
    witnessed: tuple[str, ...] = ()
    ensures: tuple = ()         # its result and case facts (row_ensures)
    # Its ensured facts that no value's facts state: what a case's guard
    # establishes, which a witness may name (fact texts)
    provides: tuple[str, ...] = ()
    # No effects and no feedback, and `pure`: equal
    # operands give an equal result (jit.md 3.7), so it folds and CSEs
    pure: bool = False
    # It takes a call's Args: it reads the homes the call names through the
    # frame, which a trace flushes before it (jit.md 6.5)
    frame_args: bool = False
    # It takes any frame/slot/home handle parameter directly in its signature
    has_frame_param: bool = False
    # Its declared result is a NewFrame: a frame it pushes, which a
    # snapshot may name as a callee frame
    new_frame: bool = False
    # A NewFrame-returning extern that also binds the callee's arguments into
    # the new frame's slots (unlike frame.Allocate or a resumed generator)
    binds_args: bool = False
    # Bit i: operand i accepts Maybe<B>/Maybe<O> (may be PyValue_NULL)
    maybe_args: int = 0
    # Bit i: case i's result payload is statically non-optional B or O (never NULL)
    nonnull_results: int = 0
    # Caller-home transfer protocol for Args-taking call externs (`call_homes(...)`)
    call_homes: CallHomes = CallHomes.NONE
    # The wired operand, counting from 1, of declared type DeadFrame that it
    # does not borrow: the frame it retires, closing every owner in its
    # slots; 0 if none
    dead_frame: int = 0
    # It releases with no drain (`releases(nodrain)`): the finalizers its
    # closes queue wait for a later drain point
    nodrain: bool = False
    # The wired operand, counting from 1, whose object its writes are of: a
    # row that declares `inits` of every field it writes, on the frame it is
    # passed new (NewFrame); 0: its writes may reach any object
    writes_through: int = 0
    # An allocator row: the init field ("Layout.field") that it sets from
    # its size operand, its layout's `alloc(SYM sets(f))`
    sets: str | None = None
    # Bit i: operand i is a struct in a slot, of C type `struct`, passed by
    # value; out: the C type of its out slot, its last operand (the module
    # docstring)
    structs: int = 0
    struct: str | None = None
    out: str | None = None
    # The case that is a span holding its container, and the case it stands
    # for (0, 0: none)
    held: tuple[int, int] = (0, 0)
    # Its `virtual(case)`: that case's index plus 1, which it takes on a
    # virtual frame; 0 if none
    virtual_case: int = 0
    # What a call of it may do to the trace's state: from the effects above
    reentry: Reentry | None = None
    mem_role: MemRole = MemRole.NONE
    mem_kind: MemKind = MemKind.NONE
    mem_domain: FieldDomain = FieldDomain.NONE
    mem_width: int = 0
    aspects: Aspect = Aspect(0)
    allowed_modes: ModeMask = ModeMask(0)
    allowed_stages: StageMask = StageMask(0)
    verifier_flags: VerifierFlag = VerifierFlag.NONE
    imm_kind: ImmediateKind = ImmediateKind.NONE
    namespace: OpNamespace = OpNamespace.UNKNOWN
    unlowered_reason: UnloweredReason | None = None

    def __post_init__(self) -> None:
        if self.reentry is None:
            object.__setattr__(self, "reentry",
                               reentry_class(self.effects, self.frame_args, self.nodrain))
        role, kind, width = MEM_OPS.get(self.name, (MemRole.NONE, MemKind.NONE, 0))
        object.__setattr__(self, "mem_role", role)
        object.__setattr__(self, "mem_kind", kind)
        object.__setattr__(self, "mem_domain", FIELD_OP_DOMAIN.get(self.name, FieldDomain.NONE))
        object.__setattr__(self, "mem_width", width)
        imm_kind = op_imm_kind(self.name, self.cases)
        object.__setattr__(self, "imm_kind", imm_kind)
        object.__setattr__(self, "namespace", op_namespace(self.name))
        unlowered = UNLOWERED_OPS.get(self.name) if self.lowering is Lowering.NONE else None
        object.__setattr__(self, "unlowered_reason", unlowered)
        aspects = op_aspects(self.name, self.cases, self.effects,
                             self.test_only, self.restartable, self.commutative,
                             imm_kind=imm_kind)
        object.__setattr__(self, "aspects", aspects)
        modes, stages, vflags = op_legality(self.name, self.lowering, self.test_only,
                                            kind, aspects)
        object.__setattr__(self, "allowed_modes", modes)
        object.__setattr__(self, "allowed_stages", stages)
        object.__setattr__(self, "verifier_flags", vflags)


def field_index(program: Program) -> dict[str, int]:
    """Each field's index ("Layout.field") in the field table"""
    return {f"{lay.name}.{f.name}": i for i, (lay, f) in enumerate(fields(program))}


def written_fields(effects, index: dict[str, int]) -> frozenset[int] | None:
    """The fields that `writes(...)` effects name, as `L.f` or `L.*`;
    ALL_FIELDS for `writes(*)`, a bare `writes`, `runs_python`, or a draining
    `releases` (without `nodrain`, since draining runs arbitrary Python
    finalizers / weakref callbacks and may mutate Frame.flags, Frame.slots,
    or any heap state).  A `releases(nodrain)` only queues finalizers, writing
    Thread.eval_breaker so a queue test after it (frame.FinalizersPending)
    reads the field again."""
    out: set[int] = set()
    for e in effects:
        if (e.effect is Effect.runs_python
                or (e.effect is Effect.writes and not e.fields)
                or (e.effect is Effect.releases and not e.nodrain)):
            return ALL_FIELDS
        if e.effect is Effect.releases:
            out.add(index["Thread.eval_breaker"])
        if e.effect is not Effect.writes:
            continue
        for name in e.fields:
            if name == "*":
                return ALL_FIELDS
            lay, _, field = name.partition(".")
            if field == "*":
                out |= {i for n, i in index.items() if n.partition(".")[0] == lay}
            else:
                out.add(index[name])
    return frozenset(out)


def wired_arg_index(x: Extern) -> dict[str, int]:
    """Map each wired parameter name to its starting trace-op operand index
    (a value-span parameter expands to two operands: ptr and length)."""
    out: dict[str, int] = {}
    i = 0
    for p in wired_params(x):
        out[p.name] = i
        i += 2 if value_span(p.type) is not None else 1
    return out


def row_new_frame(x: Extern) -> bool:
    """Whether the row's result is a frame it pushed (NewFrame), or its
    first case's one payload is the frame it bound a call's operands (Args)
    into (push_plan's entered(c)); a generator's frame is not new"""
    if isinstance(x.result, Cases):
        params = x.result.cases[0].params
        return (len(params) == 1 and params[0].type == HandleType(Handle.NewFrame)
                and any(is_args(p.type) for p in wired_params(x)))
    return x.result.type == HandleType(Handle.NewFrame)


def row_maybe_args(x: Extern) -> int:
    """Bit i: wired operand i accepts Maybe<B>/Maybe<O> (may be PyValue_NULL)."""
    mask = 0
    idx = 0
    for p in wired_params(x):
        if value_span(p.type) is not None:
            idx += 2
            continue
        if isinstance(p.type, WrapType) and p.type.wrap is Wrap.Maybe:
            mask |= 1 << idx
        idx += 1
    return mask


def row_nonnull_results(x: Extern) -> int:
    """Bit i: case i's result payload has static non-optional type B or O."""
    if isinstance(x.result, Returns):
        return 1 if isinstance(x.result.type, HandleType) and x.result.type.handle in (
            Handle.B, Handle.O) else 0
    mask = 0
    for i, case in enumerate(x.result.cases):
        if case.params and isinstance(case.params[0].type, HandleType) and (
                case.params[0].type.handle in (Handle.B, Handle.O)):
            mask |= 1 << i
    return mask


def row_call_homes(x: Extern) -> CallHomes:
    if x.call_homes is None:
        return CallHomes.NONE
    return CallHomes[x.call_homes.upper()]


def is_field_maybe(lay: Layout, f: LayoutField) -> bool:
    """Whether loading field `lay.f` can yield PyValue_NULL (Maybe<V>/Maybe<B>,
    or Frame.slots which holds potentially-vacant locals/temporaries)."""
    if lay.name == "Frame" and f.name == "slots":
        return True
    el = element_of(f.kind)
    return isinstance(el, WordKind) and el.optional


def row_binds_args(x: Extern) -> bool:
    """Whether a NewFrame-returning extern directly binds the callee's
    arguments into the pushed frame (unlike frame.Allocate or a resumed
    generator frame)."""
    if not row_new_frame(x):
        return False
    return not any(ef.fact.fact == "generator_frame" for ef in x.contract.ensures)


def row_writes_through(x: Extern, writes, index: dict[str, int]) -> int:
    """The wired operand, counting from 1, that the row's writes are of: its
    one frame parameter, when its declared `inits` cover every field it
    writes (they are fields of that frame, jit.md 3.9: a new frame, or an
    unstarted one whose start writes its image); else 0"""
    if not x.contract.inits or writes is ALL_FIELDS or not writes:
        return 0
    if not writes <= {index[name] for name in x.contract.inits}:
        return 0
    arg_idx = wired_arg_index(x)
    frames = [arg_idx[p.name] for p in wired_params(x)
              if p.type in (HandleType(Handle.NewFrame), HandleType(Handle.Frame))]
    return frames[0] + 1 if len(frames) == 1 else 0


def row_virtual_case(x: Extern) -> int:
    """The index plus 1 of the case that `virtual(case)` names, or 0: a row
    of cases with a Frame operand"""
    if x.virtual_case is None:
        return 0
    frames = [p for p in wired_params(x) if p.type == HandleType(Handle.Frame)]
    if not isinstance(x.result, Cases) or not frames:
        raise ValueError(f"{x.name}: virtual({x.virtual_case}) needs cases and a Frame operand")
    names = [k.name for k in x.result.cases]
    if x.virtual_case not in names:
        raise ValueError(f"{x.name}: virtual({x.virtual_case}) is not one of its cases")
    return names.index(x.virtual_case) + 1


def row_dead_frame(x: Extern) -> int:
    """The wired operand, counting from 1, of declared type DeadFrame that
    `borrows` does not list (the frame the row retires), or 0; a row
    retires one frame at most"""
    arg_idx = wired_arg_index(x)
    dead = [arg_idx[p.name] + 1 for p in wired_params(x)
            if p.type == HandleType(Handle.DeadFrame) and p.name not in x.contract.borrows]
    if len(dead) > 1:
        raise ValueError(f"{x.name}: retires {len(dead)} frames")
    return dead[0] if dead else 0


def row_spends(x: Extern) -> int:
    """The wired operands whose owner the row takes: an `O` parameter that
    `borrows` does not list"""
    arg_idx = wired_arg_index(x)
    out = 0
    for p in wired_params(x):
        if is_owner(p.type) and p.name not in x.contract.borrows:
            out |= 1 << arg_idx[p.name]
    return out


class Fact(enum.IntEnum):
    """The facts of a value that a trace states (_PyJIT_FACT_*): facts of
    the value itself, never of memory, so none is killed once it holds.
    IMMORTAL is no declared fact: a word that owns no count and is no
    number, what an exact type in rop_facts.UNCOUNTED implies, and NULL.
    COUNTED is none either: an object word whose tag bits are clear, so
    that it owns a count where it is an owner, which a constant's bits and
    the word of a new object (case 0 of an allocator) prove; own.Dup and
    own.Close of it are a bare increment and decrement.
    The versioned facts (versioned_facts: a fact of the type at its
    version, which declares `reads(...)`) are the exception: a log records
    them, and no trace carries them (trace_facts.c establish)."""
    INLINE_INT = 1
    INLINE_FLOAT = 2
    INLINE_NUMBER = 3
    OBJECT = 4
    TAGGED_INDEX = 5
    PRESENT = 6
    EXACT = 7
    INT_OUTSIDE = 8
    NOT_NAN = 9
    IMMORTAL = 10
    COMPACT_ASCII = 11
    EXACT_ANY_SET = 12
    EXACT_ANY_DICT = 13
    ITER_SELF = 14
    ITER_BY_INDEX = 15
    HAS_ITERNEXT_VALUE = 16
    COUNTED = 17


FACTS = {IS_INLINE_INT: Fact.INLINE_INT, IS_INLINE_FLOAT: Fact.INLINE_FLOAT,
         IS_INLINE_NUMBER: Fact.INLINE_NUMBER, IS_OBJECT: Fact.OBJECT,
         IS_TAGGED_INDEX: Fact.TAGGED_INDEX, PRESENT: Fact.PRESENT, IS_EXACT: Fact.EXACT,
         INT_OUTSIDE_INLINE: Fact.INT_OUTSIDE, NOT_NAN: Fact.NOT_NAN, IMMORTAL: Fact.IMMORTAL,
         COMPACT_ASCII: Fact.COMPACT_ASCII, EXACT_ANY_SET: Fact.EXACT_ANY_SET,
         EXACT_ANY_DICT: Fact.EXACT_ANY_DICT, ITER_SELF: Fact.ITER_SELF,
         ITER_BY_INDEX: Fact.ITER_BY_INDEX, HAS_ITERNEXT_VALUE: Fact.HAS_ITERNEXT_VALUE}
NAMES = {f: n for n, f in FACTS.items()}

# The subject of a case's fact that is the case's payload
RESULT = 0xFF


def fact_text(f: FactUse) -> str:
    return f"{f.fact}({', '.join(f.subjects)}{', ' + f.type_arg.name if f.type_arg else ''})"


def type_symbol(f: FactUse) -> str | None:
    return f.type_arg.value if f.type_arg is not None else None


HOME_TYPES = (HandleType(Handle.Src), HandleType(Handle.Local))


class ContractError(ValueError):
    """A row's declared fact that neither the trace's facts nor a witness
    carries: the generator refuses it"""


def row_requires(x: Extern) -> tuple[tuple, tuple, tuple[str, ...]]:
    """Row x's `requires(...)`, each fact in one of three forms: a fact of a
    value of one operand, (fact, the operand's index among the copy's
    operands, the exact type's C symbol or None); the same of a home the
    row takes by address, which pass 7 proves of the value the slot holds;
    or a witnessed fact (its text): one the trace's facts cannot state, a
    relation, a fact of the heap or of the context, which the template
    carries as a dependence on the check that establishes it.  A fact that
    fits none is refused (ContractError)."""
    params = list(wired_params(x))
    arg_idx = wired_arg_index(x)
    # A row that reads the frame takes a callable's home by its address
    # (rop_templates' Arg.HOME): a fact of the value is not one of an operand
    frame_args = any(is_args(p.type) for p in params)
    by_address = {p.name for p in params if frame_args and p.type in HOME_TYPES}
    out, homes, witnessed = [], [], []
    for f in x.contract.requires:
        if f.fact in FACTS and len(f.subjects) == 1 and f.subjects[0] in arg_idx:
            entry = (FACTS[f.fact], arg_idx[f.subjects[0]], type_symbol(f))
            (homes if f.subjects[0] in by_address else out).append(entry)
        elif f.fact in FACTS:
            raise ContractError(f"{x.name}: requires {fact_text(f)}, a fact of a value that "
                                "is not one of its operands")
        else:
            witnessed.append(fact_text(f))
    return tuple(out), tuple(homes), tuple(witnessed)


def case_names(x: Extern) -> list[str]:
    """The row's cases by their position in the table (rop_jit_ops.row_outcomes)"""
    if isinstance(x.result, Cases):
        return [c.name for c in x.result.cases]
    return [RESULT_CASE]


def row_ensures(x: Extern) -> tuple[tuple, tuple[str, ...]]:
    """Row x's `ensures(...)` as (case, fact, subject, the exact type's C
    symbol or None): the subject RESULT is the case's payload, which the
    fact holds of whenever the row gives it; an operand's index is a fact
    the case's guard establishes of the operand.  With the texts of those
    the trace's facts cannot state: the case is their witness (a relation,
    a heap or context fact).  A fact of a value that is neither the
    payload nor an operand is refused (ContractError)."""
    arg_idx = wired_arg_index(x)
    names = case_names(x)
    payload = {RESULT_CASE: RESULT_CASE}
    if isinstance(x.result, Cases):
        payload = {c.name: c.params[0].name for c in x.result.cases if len(c.params) == 1}
    out, unchecked = [], []
    for ef in x.contract.ensures:
        f = ef.fact
        if ef.edge in ("true", "false") and isinstance(x.result, Returns):
            unchecked.append(f"{ef.edge}.{fact_text(f)}")
            continue
        subject = None
        if len(f.subjects) == 1 and ef.edge in names:
            if payload.get(ef.edge) == f.subjects[0]:
                subject = RESULT
            elif f.subjects[0] in arg_idx:
                subject = arg_idx[f.subjects[0]]
        if f.fact not in FACTS:
            unchecked.append(f"{ef.edge}.{fact_text(f)}")
            continue
        if subject is None:
            raise ContractError(f"{x.name}: ensures {ef.edge}.{fact_text(f)}, a fact of a "
                                "value that is neither the case's payload nor an operand")
        out.append((names.index(ef.edge), FACTS[f.fact], subject, type_symbol(f)))
    return tuple(out), tuple(unchecked)


def fact_implies(program: Program, fact: Fact) -> tuple[frozenset[Fact], BuiltinType | None]:
    """The facts a fact of a value implies (lib/facts.rop), itself
    included, and the exact type it implies; for EXACT, those of every
    exact type (exact_implies adds the type's own).  A fact that implies
    one in UNCOUNTED implies IMMORTAL unless it is an inline number's."""
    if fact is Fact.IMMORTAL:
        return frozenset({Fact.IMMORTAL}), None
    if fact is Fact.COUNTED:
        return frozenset({Fact.COUNTED, Fact.OBJECT, Fact.PRESENT}), None
    if fact is Fact.EXACT:
        return frozenset({Fact.EXACT, Fact.PRESENT}), None
    out, exact = {fact}, None
    for g in implied(program.layouts.facts, FactT(NAMES[fact], None, ("v",))):
        if g.subjects != ("v",) or g.fact not in FACTS:
            continue
        if g.fact == IS_EXACT:
            out.add(Fact.EXACT)
            exact = g.type_arg
        else:
            out.add(FACTS[g.fact])
    return frozenset(out), exact


def versioned_deciders(program: Program) -> dict[Fact, str]:
    """For each versioned fact (one with no body that declares `reads(...)`:
    a fact of an object's type at its version), the row whose one deciding
    test is it, by op name: what the recorder runs to log it"""
    out = {}
    for f in Fact:
        decls = program.layouts.facts.get(NAMES.get(f, ""), ())
        if not any(d.reads for d in decls):
            continue
        rows = [x.name for x in program.externs.values()
                if x.test_decides and len(x.test) == 1 and x.test[0].fact == NAMES[f]]
        if len(rows) != 1:
            raise ContractError(f"versioned fact {NAMES[f]} is decided by {len(rows)} rows; "
                                "the log needs exactly one")
        out[f] = rows[0]
    return out


def exact_implies(program: Program, t: BuiltinType) -> frozenset[Fact]:
    """What obj.IsExact(v, t) implies (lib/facts.rop: an object unless t is
    inline), and IMMORTAL for a type in rop_facts.UNCOUNTED"""
    out = {Fact.EXACT}
    for g in implied(program.layouts.facts, FactT(IS_EXACT, t, ("v",))):
        if g.subjects == ("v",) and g.fact in FACTS and g.fact != IS_EXACT:
            out.add(FACTS[g.fact])
    if (IS_EXACT, t) in UNCOUNTED:
        out.add(Fact.IMMORTAL)
    return frozenset(out)


def uncounted_facts() -> frozenset[Fact]:
    """The facts of a value that owns no count: rop_facts.UNCOUNTED's
    untyped facts, IMMORTAL for its exact types, and a tagged index, a word
    with no object"""
    return frozenset({FACTS[f] for f, t in UNCOUNTED if t is None}
                     | {Fact.IMMORTAL, Fact.TAGGED_INDEX})


def test_facts(x: Extern) -> tuple[tuple[Fact, int, str | None], ...]:
    """The facts of row x's declared `test(...)`, each (fact, the operand's
    index among the copy's operands, the exact type's C symbol or None);
    empty unless a log decides every one"""
    if not x.test:
        return ()
    wired = [p.name for p in wired_params(x)]
    facts = []
    for f in x.test:
        if f.fact not in FACTS or len(f.subjects) != 1 or f.subjects[0] not in wired:
            return ()
        ty = f.type_arg.value if f.type_arg is not None else None
        facts.append((FACTS[f.fact], wired.index(f.subjects[0]), ty))
    return tuple(facts)


def sufficient_facts(x: Extern) -> tuple[tuple[int, int, frozenset[Fact]], ...]:
    """Row x's `sufficient(...)` sets, each (its index, an operand's index
    among the copy's operands, the facts of that operand); a set with a
    fact the trace's facts cannot state, or of a type, is left out"""
    wired = [p.name for p in wired_params(x)]
    out = []
    for k, facts in enumerate(x.sufficient):
        of: dict[int, set[Fact]] = {}
        if any(f.fact not in FACTS or len(f.subjects) != 1 or f.subjects[0] not in wired
               or f.type_arg is not None for f in facts):
            continue
        for f in facts:
            of.setdefault(wired.index(f.subjects[0]), set()).add(FACTS[f.fact])
        out += [(k, i, frozenset(fs)) for i, fs in sorted(of.items())]
    return tuple(out)


def machine_ops(program: Program) -> frozenset[str]:
    """The ops lowered to machine code: those with a `machine` row
    (lib/machine.rop, rop_machine)"""
    return frozenset(d.op for f in program.files for d in f.decls if isinstance(d, MachineRow))


def table(program: Program) -> tuple[list[Entry], list[RowCall | BuiltinCall], list[str]]:
    """The ops, the calls, and the rows that have no lowering"""
    machine = machine_ops(program)
    entries: list[Entry] = []
    calls: list[RowCall | BuiltinCall] = []
    refused: list[str] = []
    index = field_index(program)
    allocators = {allocator_name(lay.name): lay for lay in program.layouts.by_name.values()
                  if lay.alloc is not None}
    def append_trace_op(op: TraceOp) -> None:
        lowering = Lowering.MACHINE if op.name in machine else Lowering.NONE
        callee = None
        csig = "{0}"
        outcomes = ()
        scope = "0"
        if op.name in BUILTIN_CALLS:
            lowering = Lowering.CALL
            callee = len(calls)
            calls.append(BUILTIN_CALLS[op.name])
            csig = call_csig(BUILTIN_CALLS[op.name])
            outcomes = builtin_outcomes(BUILTIN_CALLS[op.name])
            scope = BUILTIN_CALLS[op.name].scope
        if Effect.runs_python in op.effects:
            writes = ALL_FIELDS
        elif op.name == "core.ColdCallIfFalse":
            writes = frozenset(i for name, i in index.items() if name != "Frame.slots")
        else:
            writes = frozenset(index[f] for f in TRACE_WRITES.get(op.name, ()))
        cases = op.cases or (op.result,)
        entries.append(Entry(op.name, op.args, op.names, "ncase" if op.cases else op.imm, cases,
                             op.effects, lowering, op.test_only, callee=callee, csig=csig,
                             outcomes=outcomes, scope=scope, writes=writes,
                             spends=TRACE_SPENDS.get(op.name, 0),
                             pure=op.name in PURE_BUILTINS,
                             commutative=op.name in rop_layouts.COMMUTATIVE,
                             new_frame=op.name == FRAME_ALLOCATE,
                             maybe_args=BUILTIN_MAYBE_ARGS.get(op.name, 0),
                             reentry=(Reentry.DRAINS
                                      if op.name == "own.DrainFence" else None)))

    for op in (*BUILTIN_OPS, *CORE_OPS, *TPL_OPS, *TRACE_OPS):
        append_trace_op(op)
    for x in program.externs.values():
        # The free-threaded build compiles tracing out
        if x.kind is RowKind.constant or x.build is Build.free_threaded:
            continue
        name = x.name
        effects = x.contract.effect_set
        contract = dict(
            writes=written_fields(x.contract.effects, index),
            nodrain=any(d.effect is Effect.releases and d.nodrain
                        for d in x.contract.effects),
        )
        try:
            call = row_call(x, program)
            csig = call_csig(call)
        except (Unsupported, KeyError) as e:
            refused.append(f"{name}: {e}")
            entries.append(Entry(name, (), (), None, (Rep.NONE,), effects, Lowering.NONE,
                                 **contract))
            continue
        requires, home_requires, witnessed = row_requires(x)
        ensures, provides = row_ensures(x)
        contract.update(spends=row_spends(x), fresh=x.name in allocators, tests=test_facts(x),
                        tests_decide=x.test_decides, sufficient=sufficient_facts(x),
                        sufficient_decides=x.sufficient_decides,
                        commutative=x.commutative,
                        restartable=x.restartable,
                        requires=requires, home_requires=home_requires,
                        witnessed=witnessed, ensures=ensures, provides=provides,
                        sets=allocator_set(program, allocators.get(x.name)),
                        pure=not effects and not x.contract.feedback
                        and x.pure,
                        frame_args=any(is_args(p.type) for p in wired_params(x)),
                        has_frame_param=any(
                            isinstance(p.type, HandleType) and p.type.handle in FRAME_HANDLES
                            for p in wired_params(x)
                        ),
                        new_frame=row_new_frame(x),
                        binds_args=row_binds_args(x),
                        maybe_args=row_maybe_args(x),
                        nonnull_results=row_nonnull_results(x),
                        call_homes=row_call_homes(x),
                        dead_frame=row_dead_frame(x),
                        virtual_case=row_virtual_case(x),
                        writes_through=row_writes_through(x, contract["writes"], index))
        # A row lowered to machine code keeps its adapter: the log compiler
        # folds constant operands and evaluates templates through it
        lowering = Lowering.MACHINE if name in machine else Lowering.CALL
        names_list: list[str] = []
        for p in wired_params(x):
            if value_span(p.type) is not None:
                names_list.extend((p.name, f"{p.name}_n"))
            else:
                names_list.append(p.name)
        names = tuple(names_list)
        args = call.args
        struct = next((c for k, c in enumerate(call.ctypes) if call.structs & (1 << k)), None)
        if call.slot is not None:
            # The out slot: the C function writes its struct's fields there
            args, names = args + (Rep.PTR,), names + ("out_slot",)
            if call.slot != "uint64_t":
                struct = call.slot
                lay = next(lay for lay in program.layouts.by_name.values()
                           if lay.ctype == call.slot)
                if contract["writes"] is not ALL_FIELDS:
                    contract["writes"] = contract["writes"] | {
                        i for n, i in index.items() if n.partition(".")[0] == lay.name}
        entries.append(Entry(name, args, names, "ncase" if len(call.cases) > 1 else None,
                             call.cases, effects, lowering, callee=len(calls), csig=csig,
                             outcomes=call.outcomes, out_kind=call.out_kind,
                             area=area_size(call), scope=call_scope(call), owned=call.owned,
                             structs=call.structs, struct=struct, out=call.slot,
                             held=held_case(call), **contract))
        calls.append(call)
    for op in TEST_OPS:
        append_trace_op(op)
    check_names(entries)
    check_coverage(entries, require_machine=False)
    return entries, calls, refused


@dataclass(frozen=True)
class ContractTest:
    """A row whose declared contract a test checks by running the row
    (test_trace_contracts): an extern or primitive with `test(...) decides`, or
    one that `ensures` facts.  tests: (fact, operand, type) whose
    conjunction its true result implies, and when decides, is implied by;
    ensures: (case, fact, subject, type), subject an operand or RESULT.
    sufficient: its `sufficient(...)` sets, each a tuple of (fact, operand,
    type), each of which implies true; sufficient_decides, true implies one.
    maybe: bit i, operand i is a Maybe word, which may be NULL (any other
    word holds a value).  excluded: why the test cannot run it on borrowed
    operands, or None."""
    name: str
    args: tuple[Rep, ...]
    maybe: int
    cases: tuple[Rep, ...]
    owned: int
    tests: tuple
    decides: bool
    requires: tuple
    ensures: tuple
    excluded: str | None
    sufficient: tuple = ()
    sufficient_decides: bool = False


def contract_tests(program: Program) -> list[ContractTest]:
    """The test table of the declarations the trace compiler trusts"""
    entries = {e.name: e for e in table(program)[0]}
    rows = []
    for x in program.externs.values():
        if x.kind is RowKind.constant:
            continue
        e = entries.get(x.name)
        if e is None or e.callee is None or not ((e.tests and e.tests_decide) or e.sufficient or e.ensures):
            continue
        excluded = None
        if e.spends or any(value_span(p.type) is not None for p in x.params):
            excluded = "it takes the owner of an operand"
        elif Effect.runs_python in e.effects or Effect.writes in e.effects:
            excluded = "it writes or runs Python"
        elif e.structs or e.out:
            excluded = "it passes a struct by pointer"
        elif e.fresh or e.sets:
            excluded = "its payload is an object its caller initializes"
        elif e.witnessed or e.home_requires:
            excluded = "it requires a fact no operand word states"
        maybe = sum(1 << i for i, p in enumerate(wired_params(x))
                    if isinstance(p.type, WrapType) and p.type.wrap is Wrap.Maybe)
        rows.append(ContractTest(e.name, e.args, maybe, e.cases, e.owned, e.tests, e.tests_decide,
                                 e.requires, e.ensures, excluded, contract_sets(e),
                                 e.sufficient_decides))
    return rows


def contract_sets(e: Entry) -> tuple:
    """Entry e's sufficient(...) sets as tuples of (fact, operand, None)"""
    sets: dict[int, list] = {}
    for k, i, facts in e.sufficient:
        sets.setdefault(k, []).extend((f, i, None) for f in sorted(facts))
    return tuple(tuple(v) for _, v in sorted(sets.items()))


class OpNamesError(Exception):
    """An op of the table whose operand names are missing or repeated"""


C_KEYWORDS = frozenset((
    "auto", "break", "case", "char", "const", "continue", "default", "do", "double", "else",
    "enum", "extern", "float", "for", "goto", "if", "inline", "int", "long", "register",
    "restrict", "return", "short", "signed", "sizeof", "static", "struct", "switch", "typedef",
    "union", "unsigned", "void", "volatile", "while", "bool"))


def check_names(entries: list[Entry]) -> None:
    """Every operand of every op has a name; a name is a C identifier; no
    name is used twice in an op, its immediate and a field op's index and
    field included"""
    for e in entries:
        if len(e.names) != len(e.args):
            raise OpNamesError(f"{e.name}: {len(e.args)} operands, {len(e.names)} names")
        if e.name in FRAME_SLOT_FIELD_OPS:
            extra = ["index"]
        elif e.name in FIELD_OPS:
            extra = ["index", "field"]
        else:
            extra = []
        every = [*e.names, *extra, *([e.imm] if e.imm else [])]
        for name in every:
            if not name.isidentifier() or name in C_KEYWORDS:
                raise OpNamesError(f"{e.name}: {name!r} is no name a view can hold")
            if every.count(name) > 1:
                raise OpNamesError(f"{e.name}: the name {name!r} is used twice")


def check_coverage(entries: list[Entry], require_machine: bool = True) -> None:
    """Build-time coverage guardrail: verify every op in the table carries an
    explicit, internally consistent effect, commutativity, and stage/mode
    legality contract."""
    seen: set[str] = set()
    for e in entries:
        if not e.name:
            raise ContractError("empty op name in JIT op table")
        if e.name in seen:
            raise ContractError(f"{e.name}: duplicate op in JIT op table")
        seen.add(e.name)
        if not isinstance(e.lowering, Lowering):
            raise ContractError(f"{e.name}: invalid lowering {e.lowering!r}")
        if not e.allowed_modes:
            raise ContractError(f"{e.name}: empty allowed_modes contract")
        if not e.allowed_stages:
            raise ContractError(f"{e.name}: empty allowed_stages contract")
        if e.lowering is Lowering.NONE:
            if ModeMask.METHOD in e.allowed_modes and (
                require_machine or Aspect.METHOD_ONLY not in e.aspects
            ):
                raise ContractError(f"{e.name}: unlowered op cannot allow METHOD mode")
            if StageMask.CODEGEN in e.allowed_stages:
                raise ContractError(f"{e.name}: unlowered op cannot allow CODEGEN stage")
        elif StageMask.CODEGEN not in e.allowed_stages:
            raise ContractError(f"{e.name}: lowered op must allow CODEGEN stage")
        if e.test_only and e.allowed_modes is not ModeMask.KERNEL:
            raise ContractError(f"{e.name}: test_only op must allow KERNEL mode only")
        if Aspect.METHOD_ONLY in e.aspects:
            if e.allowed_modes is not ModeMask.METHOD:
                raise ContractError(f"{e.name}: METHOD_ONLY op must allow METHOD mode only")
            if Aspect.METHOD_FORBIDDEN in e.aspects or e.test_only:
                raise ContractError(f"{e.name}: conflicting METHOD_ONLY and forbidden/test_only")
        if Aspect.METHOD_FORBIDDEN in e.aspects and ModeMask.METHOD in e.allowed_modes:
            raise ContractError(f"{e.name}: METHOD_FORBIDDEN op cannot allow METHOD mode")
        if Aspect.KERNEL_FORBIDDEN in e.aspects and ModeMask.KERNEL in e.allowed_modes:
            raise ContractError(f"{e.name}: KERNEL_FORBIDDEN op cannot allow KERNEL mode")
        if any(not isinstance(eff, Effect) for eff in e.effects):
            raise ContractError(f"{e.name}: non-Effect value in effects {e.effects!r}")
        want_reentry = (Reentry.DRAINS if e.name == "own.DrainFence"
                        else reentry_class(e.effects, e.frame_args, e.nodrain))
        if e.reentry is not want_reentry:
            raise ContractError(f"{e.name}: reentry {e.reentry} != {want_reentry}")
        if e.call_homes is not CallHomes.NONE and not e.frame_args:
            raise ContractError(f"{e.name}: call_homes({e.call_homes.value}) requires frame_args")
        if e.call_homes in (CallHomes.TRANSFER, CallHomes.PUSH_INIT, CallHomes.TRANSFER_INIT):
            if e.pure:
                raise ContractError(f"{e.name}: call_homes({e.call_homes.value}) cannot be pure")
        if e.call_homes is CallHomes.PUSH_INIT and not e.new_frame:
            raise ContractError(f"{e.name}: call_homes(push_init) must have new_frame")
        if e.pure and (
            e.effects or e.reentry in (Reentry.DRAINS, Reentry.PYTHON) or e.spends
        ):
            raise ContractError(f"{e.name}: pure op cannot declare effects, drain/python reentry, or spends")
        if (Aspect.COMMUTATIVE in e.aspects) != e.commutative:
            raise ContractError(f"{e.name}: COMMUTATIVE aspect out of sync with Entry.commutative")
        if e.commutative:
            if not e.pure or len(e.args) != 2 or len(e.cases) != 1 or e.args[0] is not e.args[1]:
                raise ContractError(
                    f"{e.name}: commutative op must be pure, 2 identical-rep args, 1 result case"
                )
        if Effect.runs_python in e.effects and (
            e.writes is not ALL_FIELDS or e.reentry is not Reentry.PYTHON
        ):
            raise ContractError(f"{e.name}: runs_python op must write ALL_FIELDS with PYTHON reentry")
        if e.reentry is Reentry.DRAINS and e.name not in ("own.Close", "own.DrainFence") and e.writes is not ALL_FIELDS:
            raise ContractError(
                f"{e.name}: draining release op must write ALL_FIELDS (finalizers run arbitrary Python)"
            )
        if e.mem_role is MemRole.LOAD and Effect.reads not in e.effects:
            raise ContractError(f"{e.name}: memory load op must declare reads effect")
        if e.mem_role in (MemRole.STORE, MemRole.INIT) and Effect.writes not in e.effects:
            raise ContractError(f"{e.name}: memory store/init op must declare writes effect")
        if not isinstance(e.imm_kind, ImmediateKind):
            raise ContractError(f"{e.name}: invalid imm_kind {e.imm_kind!r}")
        if (Aspect.HAS_IMM in e.aspects) != (e.imm_kind is not ImmediateKind.NONE):
            raise ContractError(
                f"{e.name}: HAS_IMM aspect out of sync with imm_kind {e.imm_kind.name}"
            )
        if (e.imm_kind is ImmediateKind.CASE_INDEX) != (len(e.cases) > 1):
            raise ContractError(
                f"{e.name}: imm_kind {e.imm_kind.name} disagrees with ncases={len(e.cases)}"
            )


def check_immediate_schema(entries: list[Entry]) -> None:
    """Verify 100% parity between Entry.imm_kind, builder immediate parameters
    (Entry.imm), and Aspect.HAS_IMM across all entries."""
    for e in entries:
        if (Aspect.HAS_IMM in e.aspects) != (e.imm_kind is not ImmediateKind.NONE):
            raise ContractError(
                f"{e.name}: HAS_IMM aspect disagrees with imm_kind {e.imm_kind.name}"
            )
        if e.name == "own.Close":
            if e.imm_kind is not ImmediateKind.CLOSE_FLAGS or e.imm is not None:
                raise ContractError(
                    f"{e.name}: must use ImmediateKind.CLOSE_FLAGS with builder imm=None"
                )
            continue
        if e.imm_kind is ImmediateKind.CLOSE_FLAGS:
            raise ContractError(f"{e.name}: only own.Close may use ImmediateKind.CLOSE_FLAGS")
        has_builder_imm = e.imm is not None
        has_schema_imm = e.imm_kind is not ImmediateKind.NONE
        if has_builder_imm != has_schema_imm:
            raise ContractError(
                f"{e.name}: builder imm={e.imm!r} disagrees with imm_kind={e.imm_kind.name}"
            )
        if (e.imm_kind is ImmediateKind.FIELD_AT) != (e.name in FIELD_OPS):
            raise ContractError(
                f"{e.name}: FIELD_AT immediate mismatch (field_op={e.name in FIELD_OPS})"
            )
        if (e.mem_kind is MemKind.FIELD) != (e.name in FIELD_OPS):
            raise ContractError(
                f"{e.name}: MemKind.FIELD mismatch (field_op={e.name in FIELD_OPS})"
            )
        if (e.mem_domain is not FieldDomain.NONE) != (e.name in FIELD_OPS):
            raise ContractError(
                f"{e.name}: FieldDomain mismatch (domain={e.mem_domain.name}, field_op={e.name in FIELD_OPS})"
            )


def check_trait_sets(
    entries: list[Entry],
    trait_sets: dict[str, frozenset[str]] | None = None,
) -> None:
    """Validate all 11 handwritten trait sets (plus MEM_OPS/NO_DRAIN_OPS) at
    generation time: reject unknown/misspelled op names and contradictory traits."""
    by_name = {e.name: e for e in entries}
    sets = HANDWRITTEN_TRAIT_SETS if trait_sets is None else trait_sets
    for set_name, ops in sets.items():
        unknown = sorted(op for op in ops if op not in by_name)
        if unknown:
            raise ContractError(
                f"trait set {set_name} references unknown op(s): {', '.join(unknown)}"
            )
    for extra_name, extra_ops in (("MEM_OPS", frozenset(MEM_OPS)),
                                  ("NO_DRAIN_OPS", NO_DRAIN_OPS)):
        unknown = sorted(op for op in extra_ops if op not in by_name)
        if unknown:
            raise ContractError(
                f"trait set {extra_name} references unknown op(s): {', '.join(unknown)}"
            )

    m_only = sets.get("METHOD_ONLY_OPS", METHOD_ONLY_OPS)
    m_forb = sets.get("METHOD_FORBIDDEN_OPS", METHOD_FORBIDDEN_OPS)
    k_forb = sets.get("KERNEL_FORBIDDEN_OPS", KERNEL_FORBIDDEN_OPS)
    overlap_mf = sorted(m_only & m_forb)
    if overlap_mf:
        raise ContractError(
            f"contradictory METHOD_ONLY_OPS & METHOD_FORBIDDEN_OPS: {', '.join(overlap_mf)}"
        )
    overlap_mk = sorted(m_only & k_forb)
    if overlap_mk:
        raise ContractError(
            f"contradictory METHOD_ONLY_OPS & KERNEL_FORBIDDEN_OPS: {', '.join(overlap_mk)}"
        )
    for op in sorted(m_only):
        if by_name[op].test_only:
            raise ContractError(f"contradictory METHOD_ONLY op {op} is test_only")
    for op in sorted(sets.get("INLINE_CASES_OPS", INLINE_CASES_OPS)):
        if len(by_name[op].cases) <= 1:
            raise ContractError(
                f"contradictory INLINE_CASES_OPS entry {op}: requires len(cases) > 1"
            )
    for op in sorted(sets.get("RC_OPS", RC_OPS)):
        if by_name[op].namespace is not OpNamespace.OWN:
            raise ContractError(f"contradictory RC_OPS entry {op}: must be in own namespace")
    for op in sorted(sets.get("LINK_WRITER_OPS", LINK_WRITER_OPS)):
        if Effect.writes not in by_name[op].effects:
            raise ContractError(
                f"contradictory LINK_WRITER_OPS entry {op}: must declare writes effect"
            )
    for op in sorted(sets.get("CONCRETE_REP_OPS", CONCRETE_REP_OPS)):
        if by_name[op].cases != (Rep.ANY,):
            raise ContractError(
                f"contradictory CONCRETE_REP_OPS entry {op}: expected cases=(Rep.ANY,)"
            )
    pinned = sets.get("PINNED_OPS", PINNED_OPS)
    dce_root = sets.get("DCE_ROOT_OPS", DCE_ROOT_OPS)
    for op in sorted(pinned):
        if op not in dce_root:
            raise ContractError(f"contradictory PINNED_OPS entry {op}: missing from DCE_ROOT_OPS")
        if op not in k_forb:
            raise ContractError(
                f"contradictory PINNED_OPS entry {op}: missing from KERNEL_FORBIDDEN_OPS"
            )
    for op in sorted(sets.get("SNAP_OPS", SNAP_OPS)):
        if Aspect.NEEDS_SNAP not in by_name[op].aspects:
            raise ContractError(f"contradictory SNAP_OPS entry {op}: missing NEEDS_SNAP aspect")


def check_unlowered_ops(
    entries: list[Entry],
    refused: list[str] | None = None,
    allowlist: dict[str, UnloweredReason] = UNLOWERED_OPS,
) -> None:
    """Require an explicit classification in UNLOWERED_OPS for every
    _PyJIT_LOWER_NONE op and forbid stale allowlist entries."""
    unlowered = {e.name for e in entries if e.lowering is Lowering.NONE}
    expected = set(allowlist)
    extra = sorted(unlowered - expected)
    if extra:
        raise ContractError(
            f"unclassified _PyJIT_LOWER_NONE op(s): {', '.join(extra)}"
        )
    stale = sorted(expected - unlowered)
    if stale:
        raise ContractError(
            f"stale UNLOWERED_OPS entry(ies) not Lowering.NONE: {', '.join(stale)}"
        )
    if refused is not None:
        refused_map: dict[str, str] = {}
        for item in refused:
            op, _, why = item.partition(": ")
            refused_map[op] = why
        for op, reason in allowlist.items():
            why = refused_map.get(op)
            if why is None:
                raise ContractError(f"{op}: classified unlowered but missing from refused list")
            if reason is UnloweredReason.TRANSFER_ROW and "transfer row" not in why:
                raise ContractError(f"{op}: expected transfer row reason, got {why!r}")
            if reason is UnloweredReason.INLINE_ONLY_PARAM and "no C type" not in why:
                raise ContractError(f"{op}: expected inline-only no C type reason, got {why!r}")


def check_inline_calls(entries: list[Entry]) -> None:
    """Validate every declared leaf inline-lowering spec against the op's
    declared lowering, honesty scope, reentry, and effect contract."""
    by_name = {e.name: e for e in entries}
    forbidden_effects = {
        Effect.runs_python, Effect.allocates, Effect.raises,
        Effect.polls, Effect.switches_frame, Effect.releases, Effect.writes,
    }
    for name, spec in INLINE_CALL_SPECS.items():
        e = by_name.get(name)
        if e is None:
            raise ContractError(f"INLINE_CALL_SPECS: unknown op {name!r}")
        if e.lowering is not Lowering.CALL:
            raise ContractError(f"{name}: inline leaf lowering requires Lowering.CALL")
        if len(e.cases) != 1:
            raise ContractError(f"{name}: inline leaf lowering requires single-case op")
        if (e.reentry is not Reentry.NONE or e.frame_args or e.has_frame_param or
                e.binds_args or e.dead_frame or e.new_frame):
            raise ContractError(f"{name}: inline leaf lowering cannot access frame or reenter")
        bad_eff = e.effects & forbidden_effects
        if bad_eff:
            raise ContractError(f"{name}: inline leaf lowering forbids effects {bad_eff!r}")
        for req_honesty in ("_PyHonesty_PYTHON", "_PyHonesty_ALLOC", "_PyHonesty_RAISE"):
            if req_honesty not in e.scope:
                raise ContractError(
                    f"{name}: inline leaf lowering requires {req_honesty} in scope {e.scope!r}"
                )


def check_full_schema(entries: list[Entry], refused: list[str] | None = None) -> None:
    """Full build-time schema validation run on every generated output."""
    check_coverage(entries, require_machine=True)
    check_immediate_schema(entries)
    check_trait_sets(entries)
    check_unlowered_ops(entries, refused)
    check_inline_calls(entries)
    by_name = {e.name: e for e in entries}
    for arity in range(5):
        cname = f"call.CValue{arity}"
        ce = by_name.get(cname)
        if ce is None:
            raise ContractError(f"{cname}: missing generic CValue call op")
        if len(ce.args) != arity + 2 or ce.reentry is not Reentry.PYTHON:
            raise ContractError(
                f"{cname}: expected {arity + 2} args and Reentry.PYTHON, "
                f"got {len(ce.args)} args and {ce.reentry}"
            )
    for e in entries:
        if e.namespace is OpNamespace.UNKNOWN:
            raise ContractError(f"{e.name}: unknown op namespace")
        if e.mem_kind is MemKind.RAW and e.mem_role is MemRole.STORE:
            if Effect.writes not in e.effects:
                raise ContractError(
                    f"{e.name}: raw memory store must declare Effect.writes"
                )


def allocator_set(program: Program, lay: Layout | None) -> str | None:
    """The init field ("Layout.field") that layout lay's allocator sets from
    its size operand (rop_layouts.allocator_sets), or None"""
    if lay is None:
        return None
    sets = sorted(rop_layouts.allocator_sets(program.layouts, lay.name))
    if len(sets) > 1:
        raise Unsupported(f"layout {lay.name}: the op table names one field an allocator sets")
    return sets[0] if sets else None


# Fields

class FieldShape(enum.Enum):
    """How a field is reached (_PyJitFieldShape)"""
    SCALAR = 0      # a scalar, a word or a pointer in the struct
    INLINE = 1      # Inline<...>: its address, or element i of an inline array
    POINTED = 2     # Ptr<Array<K>>: element i of the array the member points to


class HeapClass(enum.IntFlag):
    """Stratified heap effect class for layout fields (_PyJitHeapClass).
    Bit values match MJ_HEAP_* in Python/jit/method/opt.h."""
    NONE = 0
    CONTAINERS = 1 << 0
    SHAPES = 1 << 1
    PYTHON = 1 << 2


HEAP_CLASS_BY_NAME: dict[str, HeapClass] = {
    "none": HeapClass.NONE,
    "containers": HeapClass.CONTAINERS,
    "shapes": HeapClass.SHAPES,
    "python": HeapClass.PYTHON,
}


class EffAspect(enum.IntFlag):
    """Static op effect summary aspects (_PyJit_OpEffectAspects[_PyJIT_OP_COUNT])."""
    NONE = 0
    READS_FRAME_SLOTS = 1 << 0
    WRITES_FRAME_SLOTS = 1 << 1
    WRITES_NON_FRAME_MEM = 1 << 2
    NEEDS_DRAIN_AFTER = 1 << 3


class InlineCallKind(enum.IntEnum):
    """Generator-verified backend inline lowering for leaf CALL ops
    (_PyJitInlineCallKind)."""
    NONE = 0
    ITER_BY_INDEX = 1
    UNICODE_ASCII_CHAR = 2
    EQUAL_STRINGS = 3
    DICT_READABLE_UNLOCKED = 4
    PAIR_IDLE = 5
    EXACT_RANGE_ITER = 6
    ITER_SELF = 7
    VAL_FROM_OBJECT = 8


@dataclass(frozen=True)
class InlineCallSpec:
    """Declarative leaf inline-lowering specification validated by the generator."""
    kind: InlineCallKind
    no_call: bool           # True iff inline lowering never emits a C call (preserves GPRs)
    guard_macro: str | None = None  # Optional C preprocessor guard for enabling this lowering


INLINE_CALL_SPECS: dict[str, InlineCallSpec] = {
    "obj.IterByIndex": InlineCallSpec(InlineCallKind.ITER_BY_INDEX, True),
    "obj.UnicodeAsciiChar": InlineCallSpec(
        InlineCallKind.UNICODE_ASCII_CHAR, False, "defined(_Py_COMPACT_ASCII_OBJECT)"
    ),
    "obj.EqualStrings": InlineCallSpec(
        InlineCallKind.EQUAL_STRINGS, False, "defined(_Py_COMPACT_ASCII_OBJECT)"
    ),
    "obj.DictReadableUnlocked": InlineCallSpec(
        InlineCallKind.DICT_READABLE_UNLOCKED, True, "!defined(Py_GIL_DISABLED)"
    ),
    "obj.PairIdle": InlineCallSpec(
        InlineCallKind.PAIR_IDLE, True, "!defined(Py_GIL_DISABLED)"
    ),
    "obj.ExactRangeIter": InlineCallSpec(
        InlineCallKind.EXACT_RANGE_ITER, True, "!defined(Py_GIL_DISABLED)"
    ),
    "obj.IterSelf": InlineCallSpec(InlineCallKind.ITER_SELF, True),
    "val.FromObject": InlineCallSpec(
        InlineCallKind.VAL_FROM_OBJECT, False, "!defined(Py_GIL_DISABLED)"
    ),
}

FRAME_HANDLES = frozenset((
    Handle.Frame, Handle.NewFrame, Handle.DeadFrame,
    Handle.Src, Handle.Dst, Handle.Local, Handle.Cell, Handle.Free,
    Handle.Part, Handle.Args, Handle.SendWindow,
))


NO_DRAIN_OPS = frozenset((
    "frame.DrainFinalizers",
    "own.RetireFrame",
    "own.RetireFixed",
))


def field_is_immutable(f: LayoutField) -> bool:
    """Whether a layout field is immutable after publication (matches
    _PyJitField_IsImmutable in Python/jit/ir/api/jit_ir.h)."""
    shape = field_shape(f.kind)
    element = element_of(f.kind)
    rep = kind_rep(element)
    return (f.mutability is Mutability.init and shape is FieldShape.SCALAR
            and not owns_elements(f.kind) and rep is not Rep.WORD)


def field_heap_class(lay: Layout, f: LayoutField) -> HeapClass:
    """Static heap effect class for layout field lay.f (_PyJitFieldInfo.heap_class)."""
    if field_is_immutable(f) or lay.schema is not None:
        return HeapClass.NONE
    if lay.heap_class is None:
        raise ValueError(
            f"layout {lay.name!r} has mutable field {f.name!r} with no "
            f"heap(...) annotation in Python/register_ops/lib/layouts.rop"
        )
    cls = HEAP_CLASS_BY_NAME.get(lay.heap_class)
    if cls is None:
        raise ValueError(
            f"layout {lay.name!r} has unknown heap({lay.heap_class!r}) "
            f"(expected one of: {', '.join(HEAP_CLASS_BY_NAME)})"
        )
    return cls


def op_effect_aspects(e: Entry, writes_hc: HeapClass, frame_slots_fi: int) -> EffAspect:
    """Static effect summary bitmask for op e (_PyJit_OpEffectAspects)."""
    a = EffAspect.NONE
    writes_frame = (e.writes is ALL_FIELDS or
                    (e.writes is not None and frame_slots_fi in e.writes))
    # READS_FRAME_SLOTS: honest frame-slot observation contract for non-field/non-raw-mem ops.
    # Only ops that take a frame/slot handle, live in the frame namespace, write Frame.slots,
    # reenter/drain/run Python/poll/switch/release/raise, or invoke an arbitrary cold helper
    # can observe arbitrary Frame.slots. Pure-read/leaf helpers (e.g. PairIdle, ExactRangeIter,
    # IterByIndex, DictReadableUnlocked) never observe frame slots.
    if (e.mem_kind is not MemKind.TPL and e.mem_kind is not MemKind.FIELD and
            e.mem_kind is not MemKind.RAW and not e.pure and e.effects):
        observes_frame = (
            e.reentry is not Reentry.NONE or
            e.frame_args or e.has_frame_param or e.binds_args or
            e.dead_frame != 0 or e.new_frame or
            e.namespace is OpNamespace.FRAME or
            e.name == "core.ColdCallIfFalse" or
            writes_frame or
            bool(e.effects & {Effect.runs_python, Effect.polls, Effect.switches_frame,
                              Effect.releases, Effect.raises})
        )
        if observes_frame:
            only_writes = (e.effects <= {Effect.writes})
            if not (e.lowering is Lowering.MACHINE and e.reentry is Reentry.NONE and
                    only_writes and not e.frame_args and not e.has_frame_param and
                    not e.binds_args and not e.dead_frame and not writes_frame):
                if not (Aspect.LINK_WRITER in e.aspects and e.reentry is Reentry.NONE and only_writes):
                    a |= EffAspect.READS_FRAME_SLOTS
    # WRITES_FRAME_SLOTS: mirrors mj_call_may_write_slots / _PyJitIR_InsMayWriteFrame.
    if (e.reentry in (Reentry.DRAINS, Reentry.PYTHON) or e.binds_args or e.dead_frame or
            bool(e.effects & {Effect.runs_python, Effect.polls, Effect.switches_frame}) or
            (Effect.writes in e.effects and writes_frame)):
        a |= EffAspect.WRITES_FRAME_SLOTS
    # WRITES_NON_FRAME_MEM: writes heap/non-frame memory or may release/run Python.
    if (writes_hc is not HeapClass.NONE or e.reentry in (Reentry.DRAINS, Reentry.PYTHON) or
            bool(e.effects & {Effect.runs_python, Effect.polls, Effect.switches_frame,
                              Effect.releases})):
        a |= EffAspect.WRITES_NON_FRAME_MEM
    # NEEDS_DRAIN_AFTER: mirrors _PyMethodPlan_NeedsDrainAfter.
    if e.name not in NO_DRAIN_OPS and e.reentry in (Reentry.DRAINS, Reentry.PYTHON):
        a |= EffAspect.NEEDS_DRAIN_AFTER
    return a


def eff_aspects_text(a: EffAspect) -> str:
    bits = [f"_PyJIT_EFF_{flag.name}" for flag in (
        EffAspect.READS_FRAME_SLOTS,
        EffAspect.WRITES_FRAME_SLOTS,
        EffAspect.WRITES_NON_FRAME_MEM,
        EffAspect.NEEDS_DRAIN_AFTER,
    ) if flag in a]
    return " | ".join(bits) if bits else "0"


def heap_class_text(hc: HeapClass) -> str:
    bits = [f"_PyJIT_HEAP_{c.name}" for c in (HeapClass.CONTAINERS,
                                              HeapClass.SHAPES,
                                              HeapClass.PYTHON) if c in hc]
    return " | ".join(bits) if bits else "_PyJIT_HEAP_NONE"


def field_shape(kind) -> FieldShape:
    if isinstance(kind, InlineKind):
        return FieldShape.INLINE
    if isinstance(kind, PtrKind) and isinstance(kind.to, ArrayKind):
        return FieldShape.POINTED
    return FieldShape.SCALAR


def element_of(kind):
    """The element kind of an array field, else the field's own"""
    if isinstance(kind, InlineKind):
        return kind.of.element if isinstance(kind.of, ArrayKind) else None
    if isinstance(kind, PtrKind) and isinstance(kind.to, ArrayKind):
        return kind.to.element
    return kind


def owns_elements(kind) -> bool:
    """Whether the field's elements are owners (V, or Own<Ptr<L>>, whose
    store of an owner word is _PyValue_ObjectOwnerSteal): a store takes
    the stored value's owner and gives back the one it replaces"""
    element = element_of(kind)
    if isinstance(element, PtrKind):
        return element.own and isinstance(element.to, LayoutRef)
    return isinstance(element, WordKind) and element.owned


def kind_rep(kind) -> Rep:
    """The rep a load of an element of this kind yields"""
    if kind is None:
        return Rep.PTR
    if isinstance(kind, (WordKind, GuardedKind)):
        return Rep.WORD
    if isinstance(kind, ScalarType):
        return type_rep(kind, None) if kind.scalar is not Scalar.Unit else Rep.NONE
    return Rep.PTR


SIGNED = frozenset((Scalar.I8, Scalar.I32, Scalar.I64, Scalar.I51, Scalar.Scaled51))


def fields(program: Program) -> list[tuple[Layout, LayoutField]]:
    return [(lay, f) for lay in program.layouts.by_name.values() for f in lay.fields]


def op_words(entries: list[Entry]) -> int:
    return (len(entries) + 63) // 64


def op_bitset_text(entries: list[Entry], predicate) -> str:
    nwords = op_words(entries)
    words = [0] * nwords
    for i, e in enumerate(entries):
        if predicate(e):
            words[i // 64] |= 1 << (i % 64)
    return "{" + ", ".join(f"UINT64_C({w:#x})" for w in words) + "}"


def write_header(out: TextIO, program: Program, sources: list[str]) -> None:
    write_generated_header(__file__, sources, out)
    entries, _, refused = table(program)
    check_full_schema(entries, refused)
    out.write("#ifndef Py_INTERNAL_JIT_OPS_H\n#define Py_INTERNAL_JIT_OPS_H\n\n"
              "/* The ops a trace may hold and the fields its field ops name\n"
              " * (Tools/cases_generator/rop_jit_ops.py) */\n\n"
              "typedef enum {\n")
    for e in entries:
        out.write(f"    {op_id(e.name)},\n")
    out.write("    _PyJIT_OP_COUNT\n} _PyJitOpId;\n\nenum _PyJitFieldEnum {\n")
    for lay, f in fields(program):
        out.write(f"    {field_id(lay.name, f.name)},\n")
    out.write(
        "    _PyJIT_FIELD_COUNT\n};\n\n"
        "/* Strongly typed declared-field handle (Tier B, zero-overhead uint16_t\n"
        " * newtype). Passing a raw int or offsetof(...) where _PyJitFieldId is\n"
        " * expected is a C11 compile error; construct via JIT_FIELD(Name) or\n"
        " * jit_field_id(). */\n"
        "typedef struct {\n"
        "    uint16_t v;\n"
        "} _PyJitFieldId;\n\n"
        "static inline _PyJitFieldId\n"
        "jit_field_id(enum _PyJitFieldEnum f)\n"
        "{\n"
        "    return (_PyJitFieldId){ .v = (uint16_t)f };\n"
        "}\n\n"
        "static inline _PyJitFieldId\n"
        "jit_field_from_raw(uint16_t raw)\n"
        "{\n"
        "    return (_PyJitFieldId){ .v = raw };\n"
        "}\n\n"
        "#define JIT_FIELD(name) ((_PyJitFieldId){ .v = (uint16_t)_PyJIT_FIELD_##name })\n\n"
    )
    out.write("/* Semantic immediate kinds (Tools/cases_generator/rop_jit_ops.py) */\n"
              "typedef enum {\n"
              + "".join(f"    _PyJIT_OP_IMM_{k.name} = {int(k)},\n" for k in ImmediateKind)
              + f"    _PyJIT_OP_IMM_COUNT = {len(ImmediateKind)},\n"
              + "} _PyJitOpImmKind;\n\n")
    out.write("/* Canonical op namespaces (Tools/cases_generator/rop_jit_ops.py) */\n"
              "typedef enum {\n"
              + "".join(f"    _PyJIT_NS_{ns.name} = {int(ns)},\n"
                        for ns in OpNamespace if ns is not OpNamespace.UNKNOWN)
              + f"    _PyJIT_NS_COUNT = {int(OpNamespace.UNKNOWN)},\n"
              + "} _PyJitOpNamespace;\n\n")
    out.write("/* Disjoint storage domains for field ops (Tools/cases_generator/rop_jit_ops.py) */\n"
              "typedef enum {\n"
              + "".join(f"    _PyJIT_DOMAIN_{d.name} = {int(d)},\n" for d in FieldDomain)
              + f"    _PyJIT_DOMAIN_COUNT = {len(FieldDomain)},\n"
              + "} _PyJitFieldDomain;\n\n")
    out.write("/* The facts of a value that a trace states (rop_jit_ops.Fact), and\n"
              " * their bits in a fact set; the subject of a case's fact that is its\n"
              " * payload; the facts of a value that owns no count */\n"
              "enum {\n" + "".join(f"    _PyJIT_FACT_{f.name} = {int(f)},\n" for f in Fact)
              + f"    _PyJIT_FACT_COUNT = {max(Fact) + 1},\n"
              + f"    _PyJIT_FACT_RESULT = {RESULT:#x},\n"
              + "};\n"
              + f"#define _PyJIT_FACTS_UNCOUNTED ({facts_mask(uncounted_facts())})\n\n")
    out.write("/* Static op effect summary aspects (Tools/cases_generator/rop_jit_ops.py) */\n"
              "enum {\n"
              "    _PyJIT_EFF_READS_FRAME_SLOTS    = 1u << 0,\n"
              "    _PyJIT_EFF_WRITES_FRAME_SLOTS   = 1u << 1,\n"
              "    _PyJIT_EFF_WRITES_NON_FRAME_MEM = 1u << 2,\n"
              "    _PyJIT_EFF_NEEDS_DRAIN_AFTER    = 1u << 3,\n"
              "};\n"
              "PyAPI_DATA(const uint8_t) _PyJit_OpEffectAspects[_PyJIT_OP_COUNT];\n\n"
              "/* Immutable-after-publication field bitset generated from layouts.rop\n"
              " * (init scalar non-owned non-WORD fields). */\n"
              "PyAPI_DATA(const uint8_t) _PyJit_FieldIsImmutable[_PyJIT_FIELD_COUNT];\n\n"
              "static inline int\n"
              "_PyJitField_IsImmutable(uint16_t field)\n"
              "{\n"
              "    return field < _PyJIT_FIELD_COUNT && _PyJit_FieldIsImmutable[field] != 0;\n"
              "}\n\n"
              "/* Generator-verified inline leaf-call lowering (Tools/cases_generator/rop_jit_ops.py) */\n"
              "typedef enum {\n"
              + "".join(f"    _PyJIT_INLINE_CALL_{k.name} = {int(k)},\n" for k in InlineCallKind)
              + "} _PyJitInlineCallKind;\n"
              "PyAPI_DATA(const uint8_t) _PyJit_OpInlineCall[_PyJIT_OP_COUNT];\n"
              "PyAPI_DATA(const uint8_t) _PyJit_OpInlineNoCall[_PyJIT_OP_COUNT];\n\n"
              "/* Stage-aware op legality table (3 bytes/op; Tools/cases_generator/rop_jit_ops.py) */\n"
              "typedef enum {\n"
              "    _PyJIT_MODE_METHOD = 1u << 0,\n"
              "    _PyJIT_MODE_TRACE  = 1u << 1,\n"
              "    _PyJIT_MODE_KERNEL = 1u << 2,\n"
              "    _PyJIT_MODE_ALL    = _PyJIT_MODE_METHOD | _PyJIT_MODE_TRACE | _PyJIT_MODE_KERNEL,\n"
              "} _PyJitModeMask;\n\n"
              "typedef enum {\n"
              "    _PyJIT_STAGE_EXPANDED  = 1u << 0,\n"
              "    _PyJIT_STAGE_OPTIMIZED = 1u << 1,\n"
              "    _PyJIT_STAGE_CODEGEN   = 1u << 2,\n"
              "    _PyJIT_STAGE_ALL       = _PyJIT_STAGE_EXPANDED | _PyJIT_STAGE_OPTIMIZED | _PyJIT_STAGE_CODEGEN,\n"
              "} _PyJitStageMask;\n\n"
              "typedef enum {\n"
              "    _PyJIT_VFLAG_NONE           = 0,\n"
              "    _PyJIT_VFLAG_NO_LOWERING    = 1u << 0,\n"
              "    _PyJIT_VFLAG_REQUIRES_SNAP  = 1u << 1,\n"
              "    _PyJIT_VFLAG_REQUIRES_FRAME = 1u << 2,\n"
              "    _PyJIT_VFLAG_TEST_ONLY      = 1u << 3,\n"
              "    _PyJIT_VFLAG_METHOD_ONLY    = 1u << 4,\n"
              "    _PyJIT_VFLAG_FIELD_OP       = 1u << 5,\n"
              "    _PyJIT_VFLAG_RAW_MEM        = 1u << 6,\n"
              "    _PyJIT_VFLAG_CONCRETE_REP   = 1u << 7,\n"
              "} _PyJitVerifierFlags;\n\n"
              "typedef struct {\n"
              "    uint8_t allowed_modes;\n"
              "    uint8_t allowed_stages;\n"
              "    uint8_t verifier_flags;\n"
              "} _PyJitOpLegality;\n\n"
              "PyAPI_DATA(const _PyJitOpLegality) _PyJit_OpLegality[_PyJIT_OP_COUNT];\n\n"
              f"/* Compact IR-form legality bitsets ({op_words(entries)} x uint64_t = "
              f"{op_words(entries) * 8} bytes each) */\n"
              f"#define _PyJIT_OP_WORDS {op_words(entries)}\n"
              "PyAPI_DATA(const uint64_t) _PyJit_LegalOps_Method[_PyJIT_OP_WORDS];\n"
              "PyAPI_DATA(const uint64_t) _PyJit_LegalOps_Trace[_PyJIT_OP_WORDS];\n"
              "PyAPI_DATA(const uint64_t) _PyJit_LegalOps_Kernel[_PyJIT_OP_WORDS];\n"
              "PyAPI_DATA(const uint64_t) _PyJit_LegalOps_Lowerable[_PyJIT_OP_WORDS];\n\n"
              "/* The most operands, cases and test facts of any op, and the words of\n"
              " * a field bitset */\n"
              f"#define _PyJIT_MAX_ARGS {max(len(e.args) for e in entries)}\n"
              f"#define _PyJIT_MAX_CASES {max(len(e.cases) for e in entries)}\n"
              f"#define _PyJIT_MAX_TESTS {max(1, *(len(e.tests) for e in entries))}\n"
              f"#define _PyJIT_MAX_REQUIRES "
              f"{max(1, *(len(e.requires) + len(e.home_requires) for e in entries))}\n"
              f"#define _PyJIT_MAX_ENSURES {max(1, *(len(e.ensures) for e in entries))}\n"
              f"#define _PyJIT_MAX_SUFFICIENT {max(1, *(len(e.sufficient) for e in entries))}\n"
              f"#define _PyJIT_FIELD_WORDS {field_words(program)}\n"
              f"#define _PyJIT_EXACT_TYPES {len(exact_types(program))}\n\n"
              "#endif  /* !Py_INTERNAL_JIT_OPS_H */\n")


def view_id(name: str) -> str:
    return "_PyJitV_" + name.replace(".", "_")


def builder_id(name: str) -> str:
    return "_PyJitB_" + name.replace(".", "_")


def view_members(e: Entry) -> list[tuple[str, str]]:
    """The members of op e's view (C type, name): its operands, a field
    op's index and field, and its immediate"""
    out = [("_PyJitRef", n) for n in e.names]
    if e.name in FRAME_SLOT_FIELD_OPS:
        out.insert(1, ("_PyJitRef", "index"))
    elif e.name in FIELD_OPS:
        out.insert(1, ("_PyJitRef", "index"))
        out.append(("uint16_t", "field"))
    if e.imm:
        out.append(("int64_t", e.imm))
    return out


def view_lines(e: Entry) -> list[str]:
    """The view of op e: a struct of its named operands and immediate, and
    the functions that read an instruction as it: `from` (an instruction and
    its operands, as an emitter's rule has them), `in` (instruction ins of a
    trace) and `of` (instruction k of a trace)"""
    members = view_members(e)
    v, op = view_id(e.name), op_id(e.name)
    if not members:
        return []
    n = len(e.names)
    is_field = e.name in FIELD_OPS
    is_frame_slot = e.name in FRAME_SLOT_FIELD_OPS
    lo, hi = (n, n + 1) if is_field else (n, n)
    out = [f"typedef struct {{ {' '.join(f'{t} {m};' for t, m in members)} }} {v};",
           f"static inline {v}", f"{v}_from(const _PyJitIns *ins, const _PyJitRef *x)", "{",
           f"    _PyJitView_Check(ins, {op}, {lo}, {hi});"]
    if is_field:
        if is_frame_slot:
            out.append("    assert(ins->field == _PyJIT_FIELD_Frame_slots);")
        out.append(f"    _PyJitRef index = ins->nargs == {n + 1} ? x[1] : _PyJIT_NO_REF;")
        init = ["x[0]", "index"]
        if e.name not in FIELD_LOAD_OPS:
            init.append("x[ins->nargs - 1]")
        if not is_frame_slot:
            init.append("ins->field")
        init.append("ins->imm")
    else:
        init = [f"x[{i}]" for i in range(n)] + (["ins->imm"] if e.imm else [])
    out += [f"    return ({v}){{{', '.join(init)}}};", "}",
            f"static inline {v}", f"{v}_sp(JitInsSpan sp, uint32_t k)", "{",
            f"    const _PyJitIns *ins = &sp.ins[k];",
            f"    return {v}_from(ins, &sp.operands[ins->args]);", "}",
            f"static inline {v}", f"{v}_in(const _PyJitIR *ir, const _PyJitIns *ins)", "{",
            f"    return {v}_from(ins, _PyJitIR_Operands(ir, ins));", "}",
            f"static inline {v}", f"{v}_of(const _PyJitIR *ir, uint32_t k)", "{",
            f"    return {v}_sp(_PyJitIR_Span(ir), k);", "}"]
    return out


def builder_lines(e: Entry) -> list[str]:
    """The builder of op e: its named operands, a field op's field, and its
    immediate in; an instruction, with its snapshot and keeper unset, out.
    The caller sets rep, own, snap and keeper in the result's `ins`."""
    b, op = builder_id(e.name), op_id(e.name)
    is_frame_slot = e.name in FRAME_SLOT_FIELD_OPS
    params = [f"_PyJitRef {n}" for n in e.names]
    if is_frame_slot:
        params.insert(1, "_PyJitRef index")
    elif e.name in FIELD_OPS:
        params.insert(1, "_PyJitRef index")
        params.append("uint16_t field")
    if e.imm:
        params.append(f"int64_t {e.imm}")
    out = ["static inline _PyJitNode", f"{b}({', '.join(params) or 'void'})", "{"]
    meta = f".op = {op}, .snap = _PyJIT_NO_SNAP, .keeper = _PyJIT_NO_REF"
    if e.imm:
        meta += f", .imm = {e.imm}"
    if e.name in FIELD_OPS:
        stores = e.name not in FIELD_LOAD_OPS
        base_name = e.names[0]
        meta += ", .field = _PyJIT_FIELD_Frame_slots" if is_frame_slot else ", .field = field"
        out += [f"    _PyJitNode n = {{.ins = {{{meta}}}}};",
                "    int i = 0;",
                f"    n.args[i++] = {base_name};",
                "    if (index != _PyJIT_NO_REF) {",
                "        n.args[i++] = index;",
                "    }"]
        if stores:
            out.append("    n.args[i++] = value;")
        out += ["    n.ins.nargs = (uint8_t)i;", "    return n;", "}"]
        return out
    n = len(e.names)
    out.append(f"    return (_PyJitNode){{.ins = {{{meta}, .nargs = {n}}}"
               + (f", .args = {{{', '.join(e.names)}}}" if n else "") + "};")
    out.append("}")
    return out


def write_views(out: TextIO, program: Program, sources: list[str]) -> None:
    write_generated_header(__file__, sources, out)
    entries, _, refused = table(program)
    check_full_schema(entries, refused)
    out.write("#ifndef Py_INTERNAL_JIT_VIEWS_H\n#define Py_INTERNAL_JIT_VIEWS_H\n\n"
              "/* The views and builders of the trace ops, which pycore_jit_ir.h\n"
              " * includes after the IR's types (rop_jit_ops.write_views).\n"
              " *\n"
              " * _PyJitV_<op>_sp(sp, k), _of(ir, k), _in(ir, ins) and _from(ins, operands) read an\n"
              " * instruction as that op: its operands and its immediate by name, and\n"
              " * in an assert build a check that the instruction is that op.  An op\n"
              " * with neither has no view.  A field op's `index` is _PyJIT_NO_REF\n"
              " * when it has no index operand; its immediate `at` is the constant\n"
              " * index, or -1 for the member itself.\n"
              " *\n"
              " * _PyJitB_<op>(operands, [field,] [immediate]) makes the instruction\n"
              " * and its operands; the caller sets rep, own, snap and keeper. */\n\n"
              "typedef struct {\n    _PyJitIns ins;\n"
              "    _PyJitRef args[_PyJIT_MAX_ARGS + 1];\n} _PyJitNode;\n\n"
              "static inline void\n"
              "_PyJitView_Check(const _PyJitIns *ins, _PyJitOpId op, int min_nargs,\n"
              "                   int max_nargs)\n{\n"
              "    assert(ins->op == op);\n"
              "    assert(ins->nargs >= min_nargs && ins->nargs <= max_nargs);\n"
              "    (void)ins; (void)op; (void)min_nargs; (void)max_nargs;\n}\n\n")
    for e in entries:
        lines = [*view_lines(e), *builder_lines(e)]
        out.write("\n".join(lines) + "\n\n")
    out.write("#endif  /* !Py_INTERNAL_JIT_VIEWS_H */\n")


def exact_types(program: Program) -> list[BuiltinType]:
    """The builtin types whose obj.IsExact implies more or less than an
    object: the inline ones and those in rop_facts.UNCOUNTED"""
    return [t for t in BuiltinType
            if exact_implies(program, t) != {Fact.EXACT, Fact.PRESENT, Fact.OBJECT}]


def field_words(program: Program) -> int:
    return (len(fields(program)) + 63) // 64


def writes_text(writes: frozenset[int] | None, nwords: int) -> str:
    """A field bitset, every bit for ALL_FIELDS"""
    words = [0] * nwords
    for i in range(64 * nwords) if writes is ALL_FIELDS else writes:
        words[i // 64] |= 1 << (i % 64)
    return "{" + ", ".join(f"{w:#x}" for w in words) + "}"


def reps_text(reps: tuple[Rep, ...]) -> str:
    return "{" + ", ".join(f"_PyJIT_REP_{r.name}" for r in reps) + "}" if reps else "{0}"


def facts_mask(facts) -> str:
    return " | ".join(f"(1 << _PyJIT_FACT_{f.name})" for f in sorted(facts)) or "0"


def requires_text(requires, homes=()) -> str:
    """The required facts of operands, then those of homes by address"""
    rows = [(r, 0) for r in requires] + [(r, 1) for r in homes]
    if not rows:
        return "{{0}}"
    return "{" + ", ".join(
        f"{{_PyJIT_FACT_{f.name}, {i}, {f'(const void *)&{ty}' if ty else 'NULL'}, {home}}}"
        for (f, i, ty), home in rows) + "}"


def ensures_text(ensures) -> str:
    if not ensures:
        return "{{0}}"
    return "{" + ", ".join(
        f"{{{case}, _PyJIT_FACT_{f.name}, {subject:#x}, "
        f"{f'(const void *)&{ty}' if ty else 'NULL'}}}"
        for case, f, subject, ty in ensures) + "}"


def tests_text(tests) -> str:
    if not tests:
        return "{{0}}"
    return "{" + ", ".join(
        f"{{_PyJIT_FACT_{f.name}, {i}, {f'(const void *)&{ty}' if ty else 'NULL'}}}"
        for f, i, ty in tests) + "}"


def sufficient_text(sufficient) -> str:
    if not sufficient:
        return "{{0}}"
    return "{" + ", ".join(f"{{{k}, {i}, {facts_mask(fs)}}}" for k, i, fs in sufficient) + "}"


def aspects_text(aspects: Aspect) -> str:
    bits = [f"_PyJIT_ASPECT_{a.name}" for a in Aspect if a in aspects]
    return " | ".join(bits) if bits else "0"


def modes_text(modes: ModeMask) -> str:
    bits = [f"_PyJIT_MODE_{m.name}" for m in (
        ModeMask.METHOD, ModeMask.TRACE, ModeMask.KERNEL
    ) if m in modes]
    return " | ".join(bits) if bits else "0"


def stages_text(stages: StageMask) -> str:
    bits = [f"_PyJIT_STAGE_{s.name}" for s in (
        StageMask.EXPANDED, StageMask.OPTIMIZED, StageMask.CODEGEN
    ) if s in stages]
    return " | ".join(bits) if bits else "0"


def vflags_text(vflags: VerifierFlag) -> str:
    bits = [f"_PyJIT_VFLAG_{f.name}" for f in (
        VerifierFlag.NO_LOWERING,
        VerifierFlag.REQUIRES_SNAP,
        VerifierFlag.REQUIRES_FRAME,
        VerifierFlag.TEST_ONLY,
        VerifierFlag.METHOD_ONLY,
        VerifierFlag.FIELD_OP,
        VerifierFlag.RAW_MEM,
        VerifierFlag.CONCRETE_REP,
    ) if f in vflags]
    return " | ".join(bits) if bits else "_PyJIT_VFLAG_NONE"


def effects_text(effects: frozenset[Effect]) -> str:
    bits = [f"_PyJIT_EFFECT_{e.name}" for e in Effect if e in effects]
    return " | ".join(bits) if bits else "0"


def size_text(ctype: str | None) -> str:
    return f"sizeof({ctype})" if ctype is not None else "0"


def sets_text(sets: str | None) -> str:
    if sets is None:
        return "_PyJIT_FIELD_COUNT"
    return field_id(*sets.split("."))


def write_table(out: TextIO, program: Program, sources: list[str]) -> None:
    write_generated_header(__file__, sources, out)
    entries, calls, refused = table(program)
    check_full_schema(entries, refused)
    recipes = {c for call in calls if isinstance(call, RowCall)
               for k, c in enumerate(call.ctypes) if call.structs & (1 << k)}
    out.write("\n/* The structs that calls pass and return by value (rop_jit_ops.BY_VALUE,\n"
              " * RESULT_STRUCTS) and the recipes they pass in memory */\n")
    out.write("\n".join(by_value_checks(recipes)) + "\n")
    out.write("\n/* The evaluation adapters (rop_jit_ops.adapter_lines) and each called\n"
              " * op's outcomes (rop_jit_ops.row_outcomes) */\n\n")
    for i, call in enumerate(calls):
        out.write("\n".join(adapter_lines(call, i, program)) + "\n\n")
    for e in entries:
        if e.outcomes:
            out.write(f"static const _PyTraceCOutcome _PyTraceOutcomes_{e.callee}[] = "
                      f"{outcomes_text(e.outcomes)};\n")
    out.write("\nconst _PyJitOpInfo _PyJit_Ops[_PyJIT_OP_COUNT] = {\n")
    nwords = field_words(program)
    all_fields = fields(program)
    field_hclasses = [field_heap_class(lay, f) for lay, f in all_fields]
    frame_slots_fi = next(
        i for i, (lay, f) in enumerate(all_fields)
        if lay.name == "Frame" and f.name == "slots"
    )
    eff_aspects_list: list[tuple[str, EffAspect]] = []
    for e in entries:
        call = (f"(const void *){call_symbol(calls[e.callee])}"
                if e.lowering is Lowering.CALL else "NULL")
        eval_ = f"_PyTraceEval_{e.callee}" if e.callee is not None else "NULL"
        outcomes = f"_PyTraceOutcomes_{e.callee}" if e.outcomes else "NULL"
        if e.writes is ALL_FIELDS:
            writes_hc = HeapClass.CONTAINERS | HeapClass.SHAPES | HeapClass.PYTHON
        elif e.mem_role is MemRole.STORE and e.mem_kind is MemKind.RAW:
            writes_hc = HeapClass.CONTAINERS
        else:
            writes_hc = HeapClass.NONE
            for fi in e.writes:
                writes_hc |= field_hclasses[fi]
        eff_aspects_list.append((e.name, op_effect_aspects(e, writes_hc, frame_slots_fi)))
        out.write(f'    [{op_id(e.name)}] = {{"{e.name}", _PyJIT_LOWER_{e.lowering.name}, '
                  f'{int(e.test_only)}, {len(e.args)}, {len(e.cases)}, {reps_text(e.args)}, '
                  f'{reps_text(e.cases)}, {e.owned:#x}, {effects_text(e.effects)}, '
                  f'{call}, {eval_}, {e.csig}, {outcomes}, _PyTRACE_OUT_{e.out_kind.name}, '
                  f'{e.area}, {e.scope}, '
                  f'{len(e.tests)}, {tests_text(e.tests)}, {int(e.tests_decide)}, '
                  f'{writes_text(e.writes, nwords)}, {e.spends:#x}, {int(e.fresh)}, '
                  f'{int(e.pure)}, {int(e.frame_args)}, {int(e.new_frame)}, {int(e.binds_args)}, '
                  f'{e.maybe_args:#x}, {e.nonnull_results:#x}, JIT_HOMES_{e.call_homes.name}, '
                  f'{e.dead_frame}, {int(e.nodrain)}, '
                  f'{e.writes_through}, '
                  f'{sets_text(e.sets)}, '
                  f'{len(e.requires) + len(e.home_requires)}, '
                  f'{requires_text(e.requires, e.home_requires)}, {len(e.witnessed)}, '
                  f'{len(e.ensures)}, {ensures_text(e.ensures)}, '
                  f'{e.structs:#x}, {size_text(e.struct)}, {size_text(e.out)}, '
                  f'{e.held[0]}, {e.held[1]}, '
                  f'{len(e.sufficient)}, {sufficient_text(e.sufficient)}, '
                  f'{int(e.sufficient_decides)}, _PyJIT_REENTRY_{e.reentry.name}, '
                  f'{e.virtual_case}, _PyJIT_MEM_{e.mem_role.name}, '
                  f'_PyJIT_MEMKIND_{e.mem_kind.name}, _PyJIT_DOMAIN_{e.mem_domain.name}, '
                  f'{e.mem_width}, '
                  f'{aspects_text(e.aspects)}, {heap_class_text(writes_hc)}, '
                  f'_PyJIT_OP_IMM_{e.imm_kind.name}, _PyJIT_NS_{e.namespace.name}}},\n')
    out.write("};\n\nconst uint8_t _PyJit_OpEffectAspects[_PyJIT_OP_COUNT] = {\n")
    for ename, ea in eff_aspects_list:
        out.write(f"    [{op_id(ename)}] = {eff_aspects_text(ea)},\n")
    out.write("};\n\nconst uint8_t _PyJit_OpInlineCall[_PyJIT_OP_COUNT] = {\n")
    for e in entries:
        spec = INLINE_CALL_SPECS.get(e.name)
        if spec is None:
            continue
        if spec.guard_macro:
            out.write(f"#if {spec.guard_macro}\n")
        out.write(f"    [{op_id(e.name)}] = _PyJIT_INLINE_CALL_{spec.kind.name},\n")
        if spec.guard_macro:
            out.write("#endif\n")
    out.write("};\n\nconst uint8_t _PyJit_OpInlineNoCall[_PyJIT_OP_COUNT] = {\n")
    for e in entries:
        spec = INLINE_CALL_SPECS.get(e.name)
        if spec is None or not spec.no_call:
            continue
        if spec.guard_macro:
            out.write(f"#if {spec.guard_macro}\n")
        out.write(f"    [{op_id(e.name)}] = 1,\n")
        if spec.guard_macro:
            out.write("#endif\n")
    out.write("};\n\nstatic_assert(sizeof(_PyJitOpLegality) == 3, "
              "\"_PyJitOpLegality must stay compact (3 bytes per op)\");\n"
              "const _PyJitOpLegality _PyJit_OpLegality[_PyJIT_OP_COUNT] = {\n")
    for e in entries:
        out.write(f"    [{op_id(e.name)}] = {{{modes_text(e.allowed_modes)}, "
                  f"{stages_text(e.allowed_stages)}, {vflags_text(e.verifier_flags)}}},\n")
    out.write("};\n\n"
              "static_assert(_PyJIT_OP_WORDS * 64 >= _PyJIT_OP_COUNT, "
              "\"_PyJIT_OP_WORDS must cover every op\");\n"
              "const uint64_t _PyJit_LegalOps_Method[_PyJIT_OP_WORDS] = "
              f"{op_bitset_text(entries, lambda e: ModeMask.METHOD in e.allowed_modes)};\n"
              "const uint64_t _PyJit_LegalOps_Trace[_PyJIT_OP_WORDS] = "
              f"{op_bitset_text(entries, lambda e: ModeMask.TRACE in e.allowed_modes)};\n"
              "const uint64_t _PyJit_LegalOps_Kernel[_PyJIT_OP_WORDS] = "
              f"{op_bitset_text(entries, lambda e: ModeMask.KERNEL in e.allowed_modes)};\n"
              "const uint64_t _PyJit_LegalOps_Lowerable[_PyJIT_OP_WORDS] = "
              f"{op_bitset_text(entries, lambda e: StageMask.CODEGEN in e.allowed_stages)};\n")
    out.write("\n/* What each fact of a value implies (lib/facts.rop), itself included,\n"
              " * and the exact type it implies (rop_jit_ops.fact_implies) */\n"
              "const _PyJitFactInfo _PyJit_Facts[_PyJIT_FACT_COUNT] = {\n")
    deciders = versioned_deciders(program)
    for f in Fact:
        facts, exact = fact_implies(program, f)
        ty = f"(const void *)&{exact.value}" if exact is not None else "NULL"
        name = NAMES.get(f, f.name.lower())
        decider = f"1, {op_id(deciders[f])}" if f in deciders else "0, 0"
        out.write(f'    [_PyJIT_FACT_{f.name}] = {{"{name}", {facts_mask(facts)}, {ty}, '
                  f'{decider}}},\n')
    out.write("};\n\n/* What obj.IsExact(v, T) implies of the types where it is more than\n"
              " * an object (rop_jit_ops.exact_implies); every other type: an object */\n"
              "const _PyJitExactInfo _PyJit_ExactTypes[_PyJIT_EXACT_TYPES] = {\n")
    for t in exact_types(program):
        out.write(f"    {{(const void *)&{t.value}, {facts_mask(exact_implies(program, t))}}},\n")
    out.write("};\n\nconst _PyJitFieldInfo _PyJit_Fields[_PyJIT_FIELD_COUNT] = {\n")
    for (lay, f), hc in zip(all_fields, field_hclasses):
        shape = field_shape(f.kind)
        element = element_of(f.kind)
        rep = kind_rep(element)
        member = f"(({lay.ctype} *)0)->{f.member}"
        if shape is FieldShape.SCALAR:
            size = f"sizeof({member})"
        elif element is None:
            size = "0"
        elif isinstance(element, ScalarType):
            size = f"sizeof({c_type(element)})"
        else:
            size = "sizeof(PyValue)"
        signed = int(isinstance(element, ScalarType) and element.scalar in SIGNED)
        derive = f.derive.name.upper() if f.derive is not None else "NONE"
        via = field_id(*f.derive_via.split(".")) if f.derive_via is not None else "0"
        dom = field_domain(lay, f)
        out.write(f'    [{field_id(lay.name, f.name)}] = {{"{lay.name}.{f.name}", '
                  f'offsetof({lay.ctype}, {f.member}), {size}, _PyJIT_SHAPE_{shape.name}, '
                  f'_PyJIT_REP_{rep.name}, {signed}, {int(owns_elements(f.kind))}, '
                  f'{int(f.mutability is Mutability.init)}, {int(is_field_maybe(lay, f))}, '
                  f'_PyJIT_DOMAIN_{dom.name}, '
                  f'{heap_class_text(hc)}, '
                  f'_PyJIT_DERIVE_{derive}, {via}}},\n')
    out.write("};\n\nconst uint8_t _PyJit_FieldIsImmutable[_PyJIT_FIELD_COUNT] = {\n")
    for lay, f in all_fields:
        if field_is_immutable(f):
            out.write(f"    [{field_id(lay.name, f.name)}] = 1,\n")
    out.write("};\n")
    if refused:
        out.write("\n/* Rows with no lowering:\n" + "\n".join(f" * {s}" for s in refused)
                  + "\n */\n")
    witnessed = [f"{e.name}: requires {w}" for e in entries
                 if e.lowering is not Lowering.NONE for w in e.witnessed]
    if witnessed:
        out.write("\n/* Requirements of lowered rows that no value's facts state: the\n"
                  " * template names the check that establishes each (its witness),\n"
                  " * and pass 7 proves that check before the row:\n"
                  + "\n".join(f" * {s}" for s in witnessed) + "\n */\n")

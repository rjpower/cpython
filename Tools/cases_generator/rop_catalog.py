"""The closed catalogs of the register instruction definition language.

Types, schemas, effects, exits, operand roles, checkpoint roles, debts,
row kinds, C conventions and head layouts.  Each catalog is closed:
a new runtime concept is a reviewed change here, never a free word in a
`.rop` file.  The language reference is the F0 report's `language.md`.
"""

import enum
from dataclasses import dataclass


class Scalar(enum.Enum):
    Unit = "Unit"
    Bool = "Bool"
    U8 = "U8"
    U12 = "U12"
    U16 = "U16"
    U24 = "U24"
    U32 = "U32"
    U64 = "U64"
    I8 = "I8"
    I32 = "I32"
    I64 = "I64"
    F64 = "F64"
    I51 = "I51"
    Scaled51 = "Scaled51"
    Size = "Size"

    @property
    def bits(self) -> int:
        """The width an immediate of this type needs in a head field."""
        return SCALAR_BITS[self]


SCALAR_BITS = {
    Scalar.Unit: 0, Scalar.Bool: 1, Scalar.U8: 8, Scalar.U12: 12, Scalar.U16: 16, Scalar.U24: 24,
    Scalar.U32: 32,
    Scalar.U64: 64, Scalar.I8: 8, Scalar.I32: 32, Scalar.I64: 64, Scalar.F64: 64, Scalar.I51: 51,
    Scalar.Scaled51: 64, Scalar.Size: 64,
}


class Handle(enum.Enum):
    """Handles: values and resources that are not plain numbers.

    `B` is a borrowed PyValue, `O` an owning one.  `Src`, `Dst`, `Local`,
    `Cell`, `Free` name homes; `Name`, `Const` index the code's tables;
    `Head` is an instruction head of this image; `NearHead` and `FarHead`
    are target operands, signed and relative to the next head, of 12 and
    24 bits, which a graph reads as the `Head` they name; `Point` is a
    checkpoint."""
    B = "B"
    O = "O"
    Src = "Src"
    Dst = "Dst"
    Local = "Local"
    Cell = "Cell"
    Free = "Free"
    Name = "Name"
    Const = "Const"
    Head = "Head"
    NearHead = "NearHead"
    FarHead = "FarHead"
    Point = "Point"
    Site = "Site"
    Thread = "Thread"
    Activation = "Activation"
    Frame = "Frame"
    NewFrame = "NewFrame"
    DeadFrame = "DeadFrame"
    Code = "Code"
    Obj = "Obj"
    Fun = "Fun"
    Gen = "Gen"
    Cursor = "Cursor"
    IterPair = "IterPair"
    SendWindow = "SendWindow"
    # A projection `g.p` of a home group: a temporary home the instruction
    # reads and writes, never a local's
    Part = "Part"
    Args = "Args"
    Err = "Err"
    Route = "Route"
    Claim = "Claim"
    Pin = "Pin"
    Stamp = "Stamp"


@dataclass(frozen=True)
class HomePart:
    """One projection of a home group.  index: its declared type admits a
    tagged index (a loop's cursor is "a tagged index or nothing"), so a store
    to it is checked as a temporary."""
    name: str
    index: bool = False


# Home groups: one home field naming a run of adjacent temporaries, which
# the translator keeps for the life of the loop.  Projection i, `g.p`, is
# the home at the field plus i.
HOME_GROUP_PARTS = {
    Handle.IterPair: (HomePart("receiver"), HomePart("cursor", index=True)),
    Handle.SendWindow: (HomePart("receiver"), HomePart("cursor", index=True),
                        HomePart("value")),
}

# The open's guarantee of a home group whose cursor holds a tagged index or
# nothing: a receiver that is exactly one of these types has a present,
# tagged-index cursor (open_iter's `indexed` case, the only one that writes
# a cursor; Python/register_ops/iteration.rop).  The verifier grants
# val.Present and val.IsTaggedIndex of the cursor where obj.IsExact of the
# receiver holds.
INDEXED_RECEIVERS = {
    Handle.IterPair: ("list", "tuple"),
}
HOME_GROUPS = {h: tuple(p.name for p in ps) for h, ps in HOME_GROUP_PARTS.items()}


class Wrap(enum.Enum):
    """One-argument type constructors over types."""
    Maybe = "Maybe"
    Span = "Span"
    InOut = "InOut"
    # A home group the word defines and does not read (a loop's open)
    Out = "Out"


class SchemaCtor(enum.Enum):
    """Type constructors over a feedback schema."""
    Fb = "Fb"
    Recipe = "Recipe"
    Candidate = "Candidate"
    Rows = "Rows"
    Ticket = "Ticket"
    Arm = "Arm"


class Schema(enum.Enum):
    Binary = "Binary"
    Attr = "Attr"
    Global = "Global"
    Truth = "Truth"
    Compare = "Compare"
    Contains = "Contains"
    Item = "Item"
    Unpack = "Unpack"
    Iter = "Iter"
    Send = "Send"
    Call = "Call"
    Super = "Super"


# Every feedback site has these; `entry` covers `counter` and every field
# of the schema's entry layout (`layout ... entry(S)`, lib/layouts.rop).
FEEDBACK_ROOTS = ("counter", "entry", "handler")


class Mutability(enum.Enum):
    """Who writes a layout field: `init` only while the object is
    unpublished, `mutable` its owner, `atomic` other threads too (relaxed
    atomic loads and stores in the free-threaded build), `shared` other
    threads and signal handlers in every build (relaxed atomic access in
    every build), `acquire` other threads that publish with the store"""
    init = "init"
    mutable = "mutable"
    atomic = "atomic"
    shared = "shared"
    # Other threads write it and publish what it points to with the store:
    # acquire loads and release stores in the free-threaded build, plain
    # accesses in the GIL build
    acquire = "acquire"


class Keeps(enum.Enum):
    """A property that every write of a field preserves, which keeps the
    facts that test it.  `static`: the field never moves to or from a static
    type object (`__class__` assignment moves an object only between
    compatible heap types)."""
    static = "static"


class Derive(enum.Enum):
    """How a field of a virtual frame (a trace's inlined level that has no
    frame in memory) derives, `virtual(...)` on a field of the Frame layout,
    or on a field elsewhere that a frame's enter links.  `caller`: the
    caller's frame; `depth`: the caller's depth plus one; `code`: the level's
    code; `function`: the level's function; `via`: a field of the function
    (`virtual(via(Function.f))`); `zero`: 0 or NULL; `homes`: the level's
    homes; `link`: written when the frame materializes (the caller's links,
    the thread's frame); `arena`: the thread's arena top, which counts the
    virtual frames' sizes, the room their materialization takes; `escape`:
    no derivation: a read materializes the frame first."""
    caller = "caller"
    depth = "depth"
    code = "code"
    function = "function"
    via = "via"
    zero = "zero"
    homes = "homes"
    link = "link"
    arena = "arena"
    escape = "escape"


class DeallocKind(enum.Enum):
    """A layout's destructor class (jit.md §2.3)"""
    leaf = "leaf"
    owns = "owns"
    custom = "custom"


class LayoutRole(enum.Enum):
    """What a layout with a schema describes: a feedback entry (`Fb<S>`) or
    a recipe copied out of one (`Recipe<S>`)"""
    entry = "entry"
    recipe = "recipe"


class AccessMode(enum.Enum):
    read = "read"
    write = "write"


class Effect(enum.Enum):
    """The effect vocabulary of the declarations."""
    reads = "reads"
    writes = "writes"
    allocates = "allocates"
    raises = "raises"
    releases = "releases"
    runs_python = "runs_python"
    polls = "polls"
    switches_frame = "switches_frame"


READ_ONLY_EFFECTS = frozenset({Effect.reads})


class MonitoringEvent(enum.Enum):
    """The sys.monitoring events that a family's observer arm can fire,
    by the names of PY_MONITORING_EVENT_*.  LINE and INSTRUCTION are not a
    family's: every word has them."""
    PY_START = "PY_START"
    PY_RESUME = "PY_RESUME"
    PY_RETURN = "PY_RETURN"
    PY_YIELD = "PY_YIELD"
    CALL = "CALL"
    JUMP = "JUMP"
    BRANCH = "BRANCH"
    BRANCH_LEFT = "BRANCH_LEFT"
    BRANCH_RIGHT = "BRANCH_RIGHT"
    STOP_ITERATION = "STOP_ITERATION"
    RAISE = "RAISE"
    EXCEPTION_HANDLED = "EXCEPTION_HANDLED"
    PY_UNWIND = "PY_UNWIND"
    PY_THROW = "PY_THROW"
    RERAISE = "RERAISE"
    C_RETURN = "C_RETURN"
    C_RAISE = "C_RAISE"


class Region(enum.Enum):
    inline = "inline"
    shared = "shared"
    split = "split"


class FrameRole(enum.Enum):
    current = "current"
    caller = "caller"
    child = "child"
    consumer = "consumer"
    external = "external"


class PcRole(enum.Enum):
    site = "site"
    next_head = "next_head"
    target = "target"
    resume_head = "resume_head"
    saved_origin = "saved_origin"
    # Where a monitoring hook left the frame's instruction pointer (a callback
    # may have moved it): the error is raised from there
    left = "left"


class ExcRole(enum.Enum):
    clear = "clear"
    pending = "pending"
    handled = "handled"
    inherited = "inherited"


class DebtKind(enum.Enum):
    """The linear operands of `publish ... retire [...]`."""
    spent = "spent"
    old = "old"
    owned = "owned"


class RowKind(enum.Enum):
    """Row kinds: `extern`, a C function or C expression with a declared
    signature, effects and cases (jit.md 3.7), called from every tier; a
    row that leaves the word itself is an extern bound with the `transfer`
    convention.  `constant` is a `const` declaration: a named C constant
    expression, used as a nullary operation."""
    extern = "extern"
    constant = "constant"


# The arm exits and their payload types.  `again`'s ticket is over the
# family's feedback schema: the checker substitutes it for SCHEMA_VAR.
class ExitKind(enum.Enum):
    next = "next"
    branch = "branch"
    jump = "jump"
    miss = "miss"
    again = "again"
    raise_ = "raise"
    # Propagates an exception the word already reported: no traceback
    # entry and no RAISE event (the old `goto exception_unwind`)
    unwind = "unwind"
    enter = "enter"
    return_ = "return"
    yield_ = "yield"
    exit = "exit"
    redirect = "redirect"


# The static evidence that selects an arm of a family without a miss
# (`select(...)`): the translator, or a static word array, knows it when it
# emits the word.  Each dimension has exactly one member that holds; an arm
# names at most one member per dimension, and omitting a dimension admits
# every member of it.
class Select(enum.Enum):
    thread_frame = "thread_frame"          # the code runs in a thread frame
    generator_frame = "generator_frame"    # in a generator-owned frame
    entry_frame = "entry_frame"            # the evaluator's entry frame
    vacant_scratch = "vacant_scratch"      # every temporary but the operand is vacant
    live_scratch = "live_scratch"          # some other temporary may hold a value
    transfer = "transfer"                  # Move: each source's owner goes to its destination
    copy = "copy"                          # Move: each destination takes a second owner
    pool = "pool"                          # Const: the code's constant
    small = "small"                        # Const: an immediate int
    common = "common"                      # Const: an interpreter root
    bound = "bound"                        # LocalRead: the compiler proved the local bound
    checked = "checked"                    # LocalRead: the local may be unbound
    store = "store"                        # LocalWrite: the value is present
    restore = "restore"                    # LocalWrite: a saved binding, maybe absent
    uninterrupted = "uninterrupted"        # Jump: no poll (a forward jump, a yield-from loop's)
    interruptible = "interruptible"        # Jump: a backedge polls
    jit_off = "jit_off"                    # the baseline JIT is off
    jit_on = "jit_on"                      # the baseline JIT is on, so a backedge warms the code
    unary = "unary"                        # Intrinsic: one object in, one out
    import_star = "import_star"            # Intrinsic: writes the locals namespace
    stopiteration = "stopiteration"        # Intrinsic: a generator's StopIteration conversion
    binary = "binary"                      # Intrinsic: type parameters, exception groups, isinstance
    attr = "attr"                          # Intrinsic: an attribute by a name the instruction cannot hold
    named = "named"                        # NamespaceRead: a name in the locals, globals and builtins
    global_read_scope = "global_read_scope"  # NamespaceRead: wide-index global/builtin read
    locals_scope = "locals_scope"          # NamespaceRead: the locals themselves
    build_class_scope = "build_class_scope"  # NamespaceRead: the builtins' __build_class__
    name_scope = "name_scope"              # NamespaceWrite: the locals
    global_scope = "global_scope"          # NamespaceWrite: the globals
    eager_import = "eager_import"          # Import: forced eager
    policy_import = "policy_import"        # Import: lazy when the policy says so
    lazy_import = "lazy_import"            # Import: `lazy import`
    module_kept = "module_kept"            # ImportFrom: the module stays for the next read
    module_spent = "module_spent"          # ImportFrom: the last read spends the module
    tuple = "tuple"                        # Build: a tuple display
    list = "list"                          # Build: a list display
    set = "set"                            # Build: a set display
    map = "map"                            # Build: a dict display
    append = "append"                      # AddElement: a list takes the item
    add = "add"                            # AddElement: a set takes the item
    extend = "extend"                      # UpdateContainer: a list takes an iterable
    union = "union"                        # UpdateContainer: a set takes an iterable
    overlay = "overlay"                    # UpdateContainer: a dict takes a mapping
    join = "join"                          # BuildText: the pieces of an f-string
    interpolation = "interpolation"        # BuildText: one `{value!c}` of a template
    interpolation_format = "interpolation_format"  # BuildText: one `{value!c:spec}` of a template
    template = "template"                  # BuildText: the strings and interpolations of a template
    present = "present"                    # the family's optional operands hold values
    absent = "absent"                      # its optional operands are vacant


SELECT_DIMENSIONS: dict[str, tuple[Select, ...]] = {
    "frame": (Select.thread_frame, Select.generator_frame, Select.entry_frame),
    "scratch": (Select.vacant_scratch, Select.live_scratch),
    "move": (Select.transfer, Select.copy),
    "const": (Select.pool, Select.small, Select.common),
    "read": (Select.bound, Select.checked),
    "write": (Select.store, Select.restore),
    "interrupt": (Select.uninterrupted, Select.interruptible),
    "jit": (Select.jit_off, Select.jit_on),
    "intrinsic1": (Select.unary, Select.import_star, Select.stopiteration),
    "intrinsic2": (Select.binary, Select.attr),
    "name_read": (Select.named, Select.global_read_scope, Select.locals_scope, Select.build_class_scope),
    "namespace": (Select.name_scope, Select.global_scope),
    "import_kind": (Select.eager_import, Select.policy_import, Select.lazy_import),
    "module_use": (Select.module_kept, Select.module_spent),
    "display": (Select.tuple, Select.list, Select.set, Select.map),
    "element": (Select.append, Select.add),
    "update": (Select.extend, Select.union, Select.overlay),
    "text": (Select.join, Select.interpolation, Select.interpolation_format, Select.template),
    "operand": (Select.present, Select.absent),
}


# The environment every graph may read: the declared execution context
ENVIRONMENT = {
    "thread": Handle.Thread,
    "activation": Handle.Activation,
    "frame": Handle.Frame,
    "site": Handle.Site,
    "next_head": Handle.Head,
}

# The C expression of each implicit name.  The prologue of a case binds the
# names: `this_instr` is the head's address, `next_instr` the head after the
# instruction.  The activation has no C value yet and is not listed.
ENVIRONMENT_C = {
    "thread": "tstate",
    "frame": "frame",
    "site": "this_instr",
    "next_head": "next_instr",
}

# Types of which an owner, error or resource must be accounted for: `_`
# cannot discard them (rule 2), and F1 tracks them as linear tokens.
LINEAR_HANDLES = frozenset({Handle.O, Handle.Err, Handle.Claim, Handle.Pin,
                            Handle.NewFrame, Handle.DeadFrame, Handle.Route})
LINEAR_SCHEMA_CTORS = frozenset({SchemaCtor.Ticket})


class BuiltinType(enum.Enum):
    """The builtin types a fact may name, and their C type objects (the
    names an `exact(...)` fact uses), so a check compares them directly."""
    int = "PyLong_Type"
    float = "PyFloat_Type"
    complex = "PyComplex_Type"
    bool = "PyBool_Type"
    NoneType = "_PyNone_Type"
    str = "PyUnicode_Type"
    bytes = "PyBytes_Type"
    bytearray = "PyByteArray_Type"
    list = "PyList_Type"
    tuple = "PyTuple_Type"
    dict = "PyDict_Type"
    frozendict = "PyFrozenDict_Type"
    set = "PySet_Type"
    frozenset = "PyFrozenSet_Type"
    range = "PyRange_Type"
    range_iterator = "PyRangeIter_Type"
    list_iterator = "PyListIter_Type"
    tuple_iterator = "PyTupleIter_Type"
    dict_itemiterator = "PyDictIterItem_Type"
    dict_items = "PyDictItems_Type"
    dict_values = "PyDictValues_Type"
    enumerate = "PyEnum_Type"
    slice = "PySlice_Type"
    function = "PyFunction_Type"
    method = "PyMethod_Type"
    builtin_function = "PyCFunction_Type"
    method_descriptor = "PyMethodDescr_Type"
    classmethod = "PyClassMethod_Type"
    property = "PyProperty_Type"
    cell = "PyCell_Type"
    code = "PyCode_Type"
    generator = "PyGen_Type"
    coroutine = "PyCoro_Type"
    async_generator = "PyAsyncGen_Type"
    async_generator_asend = "_PyAsyncGenASend_Type"
    type = "PyType_Type"
    module = "PyModule_Type"
    super = "PySuper_Type"
    object = "PyBaseObject_Type"

    @enum.property
    def inline(self) -> bool:
        """A value of the type may be an inline word rather than an object
        (pycore_value.h): its encoding states its type, with no field"""
        return self in INLINE_TYPES


INLINE_TYPES = frozenset({BuiltinType.int, BuiltinType.float})


class TestKind(enum.Enum):
    """The declared types of an arm's operands (`arm F.A(op: T)`): what the
    translator guarantees of an operand, each a fact the model has, which the
    arm's entry asserts in assert builds and the verifier grants there.
    `Src<T>`: obj.IsExact(op, T) for a builtin type T that is not inline;
    `Index`: val.IsTaggedIndex(op); `Exception`: obj.IsException(op);
    `Enum<E>{M, ...}`: the operand is one of the members."""
    exact = "exact"
    index = "Index"
    exception = "Exception"
    members = "members"




# Encoding.  A family's encoding is derived from its operand types (V8
# derives a bytecode's from its operand types); there is no layout to
# declare.  The head's low 16 bits are handler and flags; A, B, C and D are
# its 12-bit operand fields.  P0..P7 are the 16-bit fields of up to two
# operand words that follow the head.  Vectors (spans, argument
# descriptors) follow in a variable payload.
class Slot(enum.Enum):
    A = (16, 12)
    B = (28, 12)
    C = (40, 12)
    D = (52, 12)
    P0 = (64, 16)
    P1 = (80, 16)
    P2 = (96, 16)
    P3 = (112, 16)
    P4 = (128, 16)
    P5 = (144, 16)
    P6 = (160, 16)
    P7 = (176, 16)

    @property
    def offset(self) -> int:
        return self.value[0]

    @property
    def width(self) -> int:
        return self.value[1]

    @property
    def word(self) -> int:
        """0 for the head, 1 and 2 for the operand words."""
        return self.offset // 64


# Fixed fields are filled in this order (the packing rule, rop_check.pack)
SLOT_ORDER = tuple(Slot)


class FieldKind(enum.Enum):
    """What an operand field holds.  A home, index or feedback field needs
    12 bits, a target its declared width (TARGET_BITS); an operand whose
    value does not fit at run time goes through the Wide descriptor.  An
    immediate needs its type's width; a vector takes no fixed field."""
    home = "home"
    imm = "imm"
    name = "name"
    const = "const"
    feedback = "feedback"
    target = "target"
    vector = "vector"
    flag = "flag"


INDEX_BITS = 12
# One-bit enums that live in a flag of the word's handler field rather than
# in a field: the enum's name and the flag's bit (pycore_ir.h IR_F_*)
HEAD_FLAG_ENUMS = {"Interrupt": 15}
TARGET_BITS = {Handle.NearHead: 12, Handle.FarHead: 32}
# Widest immediate the rule packs: two adjacent fields of one word
WIDEST_IMMEDIATE = 32


# C conventions: how a C entry point's result maps onto the row's logical
# result, as data.  F2 generates every adapter from these records with one
# generic mapping and no per-convention code.
class CReturn(enum.Enum):
    """What the C function returns."""
    void = "void"
    bool = "bool"
    scalar = "scalar"            # the C scalar of the logical scalar type
    value = "PyValue"            # an owned or inline word
    borrow = "PyValueBorrow"
    pointer = "pointer"          # an object or frame pointer handle
    handle = "handle"            # the C type of the row's logical handle result
    int_status = "int"
    status_value = "_PyStatusValue"   # {int status; PyValue value;}
    case_payload = "case_payload"     # {int64_t index; T payload;} (CASE_PAYLOAD_C)


class CTest(enum.Enum):
    """The test of the C result that selects an outcome."""
    always = "always"
    true = "true"
    false = "false"
    nonnull = "nonnull"
    null = "null"
    negative = "negative"
    zero = "zero"
    positive = "positive"
    nonnegative = "nonnegative"
    nonzero = "nonzero"


class CSource(enum.Enum):
    """Where a payload component of an outcome comes from."""
    result = "result"                # the C return value itself
    value = "value"                  # a status_value's value field
    exception = "exception"          # the pending exception: an Err token
    nonzero = "nonzero"              # the C result compared with 0, as a Bool
    out = "out"                      # the scalar written through the last C parameter
    token = "token"                  # a proof with no runtime value (a Ticket)


@dataclass(frozen=True, slots=True)
class COutcome:
    """One logical outcome: when `test` holds of `subject` (the result or a
    status field), the row produced the case at this position, with payload
    from `payload`; `raised` says an exception is set."""
    test: CTest
    subject: CSource
    payload: tuple[CSource, ...]
    raised: bool
    # The logical case this outcome selects, when the convention fixes it by
    # name; None leaves it to the row's case order
    case: str | None = None


@dataclass(frozen=True, slots=True)
class Convention:
    """`single` conventions map onto `-> T` rows (one outcome); the others
    onto `cases(...)` with exactly len(outcomes) cases, in order."""
    name: str
    returns: CReturn
    single: bool
    outcomes: tuple[COutcome, ...]
    # The C result is the index of the case, in declaration order; a case
    # with one payload value gets it through the last C parameter.  The row
    # declares any number of cases.
    indexed: bool = False
    # The callee performs the exit that each case names (TRANSFER_EXITS) and
    # does not return: the cases are stated for the checker and the tracer
    transfer: bool = False
    # The row reads the frame's pc as the word that entered a child, which a
    # completion word completes: the arm does not publish its own
    at_site: bool = False


def _conv(name: str, returns: CReturn, *outcomes: COutcome, single: bool = False
          ) -> Convention:
    return Convention(name, returns, single, outcomes)


_RES, _VAL, _EXC = CSource.result, CSource.value, CSource.exception

CONVENTIONS: dict[str, Convention] = {c.name: c for c in (
    _conv("unit", CReturn.void, COutcome(CTest.always, _RES, (), False), single=True),
    _conv("bool", CReturn.bool, COutcome(CTest.always, _RES, (_RES,), False), single=True),
    # An int test (nonzero is true) as a Bool
    _conv("int_as_bool", CReturn.int_status,
          COutcome(CTest.always, _RES, (CSource.nonzero,), False), single=True),
    _conv("scalar", CReturn.scalar, COutcome(CTest.always, _RES, (_RES,), False),
          single=True),
    # A `const` declaration: the C constant expression itself, no call
    _conv("constant", CReturn.scalar, COutcome(CTest.always, _RES, (_RES,), False),
          single=True),
    _conv("value", CReturn.value, COutcome(CTest.always, _RES, (_RES,), False),
          single=True),
    _conv("borrow", CReturn.borrow, COutcome(CTest.always, _RES, (_RES,), False),
          single=True),
    # The result is the C type of the logical handle (Err)
    _conv("handle", CReturn.handle, COutcome(CTest.always, _RES, (_RES,), False),
          single=True),
    _conv("pointer", CReturn.pointer, COutcome(CTest.always, _RES, (_RES,), False),
          single=True),
    # ok(v) when the word is not NULL, err(e) with the exception set
    _conv("value_or_null", CReturn.value,
          COutcome(CTest.nonnull, _RES, (_RES,), False),
          COutcome(CTest.null, _RES, (_EXC,), True)),
    # Always raises: void, with the exception set
    _conv("raised", CReturn.void, COutcome(CTest.always, _RES, (_EXC,), True)),
    # A pointer, or NULL with the exception set
    _conv("pointer_or_raised", CReturn.pointer,
          COutcome(CTest.nonnull, _RES, (_RES,), False),
          COutcome(CTest.null, _RES, (_EXC,), True)),
    # A transfer row: the callee leaves the word by the exit its case names
    # (TRANSFER_EXITS), so no C result selects the case
    Convention("transfer", CReturn.void, False, (), transfer=True),
    # A transfer row that completes the word that entered a child
    # (frame.CompleteCall): the pc it reads is that word's
    Convention("completion", CReturn.void, False, (), transfer=True, at_site=True),
    # hit(p)/absent(): a pointer or NULL, no exception
    _conv("pointer_or_null", CReturn.pointer,
          COutcome(CTest.nonnull, _RES, (_RES,), False),
          COutcome(CTest.null, _RES, (), False)),
    # hit(v)/absent(): the bool says whether the value written through the
    # last parameter is there; no exception
    _conv("bool_out_hit", CReturn.bool,
          COutcome(CTest.true, _RES, (CSource.out,), False, "hit"),
          COutcome(CTest.false, _RES, (), False, "absent")),
    # ok(v, w) when the word is not NULL, w written through the last
    # parameter; err(e) with the exception set
    _conv("value_out_or_null", CReturn.value,
          COutcome(CTest.nonnull, _RES, (_RES, CSource.out), False),
          COutcome(CTest.null, _RES, (_EXC,), True)),
    # k(): the int is the position of the case among the row's cases
    Convention("case_index", CReturn.int_status, False, (), True),
    # k(v): a struct of the position of the case and the payload of the case
    # that has one, which comes back in the result's second word
    Convention("case_payload", CReturn.case_payload, False, (), True),
    # A status int: 0 is success, negative raised
    _conv("int_zero_ok", CReturn.int_status,
          COutcome(CTest.zero, _RES, (), False),
          COutcome(CTest.negative, _RES, (_EXC,), True)),
    # ok(h): zero, the scalar written through the last parameter; err(e):
    # negative, the exception set
    _conv("out_or_raised", CReturn.int_status,
          COutcome(CTest.zero, _RES, (CSource.out,), False),
          COutcome(CTest.negative, _RES, (_EXC,), True)),
    # ok(h): zero, the scalar written through the last parameter; moved:
    # positive, the frame moved (the token is the route to the word);
    # negative raised
    _conv("out_redirect", CReturn.int_status,
          COutcome(CTest.zero, _RES, (CSource.out,), False),
          COutcome(CTest.positive, _RES, (CSource.token,), False),
          COutcome(CTest.negative, _RES, (_EXC,), True)),
    # ok(vals): zero, the items the publish writes (a Span<O>) written
    # through the last parameter; err(e): negative, the exception set and
    # nothing held
    _conv("items_or_raised", CReturn.int_status,
          COutcome(CTest.zero, _RES, (CSource.out,), False),
          COutcome(CTest.negative, _RES, (_EXC,), True)),
    # ok(vals) as items_or_raised; changed(): positive, nothing held and no
    # exception (the source is not what the guard saw any more)
    _conv("items_changed_or_raised", CReturn.int_status,
          COutcome(CTest.zero, _RES, (CSource.out,), False),
          COutcome(CTest.positive, _RES, (), False),
          COutcome(CTest.negative, _RES, (_EXC,), True)),
    # A truth int: 1 true, 0 false, negative raised
    _conv("int_truth", CReturn.int_status,
          COutcome(CTest.positive, _RES, (), False),
          COutcome(CTest.zero, _RES, (), False),
          COutcome(CTest.negative, _RES, (_EXC,), True)),
    # A branch event: zero ran on, positive moved the frame (the token is the
    # route to the word), negative raised
    _conv("int_redirect", CReturn.int_status,
          COutcome(CTest.zero, _RES, (), False),
          COutcome(CTest.positive, _RES, (CSource.token,), False),
          COutcome(CTest.negative, _RES, (_EXC,), True)),
    # A value that an event may take: zero the value, positive moved the
    # frame (the token is the route to the word), negative raised
    _conv("value_redirect", CReturn.status_value,
          COutcome(CTest.zero, _RES, (_VAL,), False),
          COutcome(CTest.positive, _RES, (CSource.token,), False),
          COutcome(CTest.negative, _RES, (_EXC,), True)),
    # An adaptation status: positive changed (the ticket is a proof, not a
    # value), zero same, negative blocked; none of them raises
    _conv("ticket_status", CReturn.int_status,
          COutcome(CTest.positive, _RES, (CSource.token,), False),
          COutcome(CTest.zero, _RES, (), False),
          COutcome(CTest.negative, _RES, (), False)),
    # bool tests as two cases: true first
    _conv("bool_cases", CReturn.bool,
          COutcome(CTest.true, _RES, (), False),
          COutcome(CTest.false, _RES, (), False)),
    # A checked scalar operation: the bool says whether it overflowed, and the
    # scalar written through the last parameter is the result (false, the
    # `fits` case) or the wide result (true, the `overflow` case)
    _conv("bool_out", CReturn.bool,
          COutcome(CTest.false, _RES, (CSource.out,), False, "fits"),
          COutcome(CTest.true, _RES, (CSource.out,), False, "overflow")),
    # _PyStatusValue of an optional lookup: found(value) for a positive
    # status, missing() for zero, raised for a negative one
    _conv("status_optional", CReturn.status_value,
          COutcome(CTest.positive, _RES, (_VAL,), False),
          COutcome(CTest.zero, _RES, (), False),
          COutcome(CTest.negative, _RES, (_EXC,), True)),
    # A loop step as _PyStatusValue: positive an item, its value the first
    # payload and the next cursor written through the last parameter; zero
    # the end, its value the payload; negative raised
    _conv("step_out", CReturn.status_value,
          COutcome(CTest.positive, _RES, (_VAL, CSource.out), False),
          COutcome(CTest.zero, _RES, (_VAL,), False),
          COutcome(CTest.negative, _RES, (_EXC,), True)),
    # _PyStatusValue: status 1 an item (the next cursor written through the last
    # parameter), 0 the end; neither raises
    _conv("step_pair", CReturn.status_value,
          COutcome(CTest.positive, _RES, (_VAL, CSource.out), False),
          COutcome(CTest.zero, _RES, (_VAL,), False)),
    # _PyStatusValue: status 0 the value, 1 the second kind, -1 raised
    _conv("status_value", CReturn.status_value,
          COutcome(CTest.zero, _RES, (_VAL,), False),
          COutcome(CTest.positive, _RES, (_VAL,), False),
          COutcome(CTest.negative, _RES, (_EXC,), True)),
)}


# A transfer row's cases: each is named for the arm exit that the callee
# performs, and its payload is that exit's (a raise's point is the arm's)
TRANSFER_EXITS = {
    "jump": "jump", "branch": "branch", "return": "return",
    "redirect": "redirect", "exit": "exit", "raise": "raise",
}


# The evidence an extern with a C body carries (root, 2026-11-24): the
# review note and why its effects and exits hold.
EVIDENCE_KEYS = ("review", "contract")


__all__ = [n for n in dir() if not n.startswith("_")]


# An extern receives values, never homes (jit.md 3.7).  The leaves that keep a
# home parameter, each for a stated reason:
# - RETIRING_EXTERNS close the homes of an operation that failed: the homes
#   are what they act on, so no value can stand for them;
# - HOME_PERMUTATIONS only move the owners of homes among those homes (a
#   rename, not an operation on a value);
# - an extern's `Args` parameter: the call's operands, which the extern reads in
#   place through the frame (a trace flushes the frame before the call);
# - CALLEE_TAKERS take the callable's owner out of its home with the call's
#   operands: they move a temporary's owner into the new frame or generator
#   and duplicate a local's (IR_F_LOCAL_B), or release a bound method's
#   operand, so the home, not a value, is what they act on.  The other call
#   leaves take the callable as a value (`%fn: B`).
RETIRING_EXTERNS = frozenset({
    "own.RetireFailedCall", "own.RetireFailedOperand", "own.RetireFailedArgs",
    "own.RetireFailedHeldEx", "own.RetireSources",
})
HOME_PERMUTATIONS = frozenset({"frame.RotateHomes"})
CALLEE_TAKERS = frozenset({
    "own.ReleaseCallable", "call.NewGenerator", "call.PushPython",
    "call.PrepareWeakMethod", "call.PrepareObserved",
    "call.PushPythonEx", "call.PushPlan", "call.PlanGenerator",
})
HOME_HANDLES = frozenset({Handle.Src, Handle.Dst, Handle.Local, Handle.Cell, Handle.Free})

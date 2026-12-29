/*
 * Shared 64-bit register IR word encoding, slot/feedback layout, and
 * _PyCodeIR / _PyCodeExec definitions bridging RegCFG lowering
 * (Python/regcfg/, Python/ir_assemble.c), the interpreter evaluator, and both
 * JITs.
 *
 * 12-bit fields, feedback ordinals, and slot-class flags must stay consistent
 * per _PyCodeExec; _PyCodeIR words stay immutable on PyCodeObject while each
 * _PyCodeExec owns mutable handlers and feedback.
 */

#ifndef Py_INTERNAL_IR_H
#define Py_INTERNAL_IR_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "opcode.h"              // NB_ADD
#include "ir_handler_ids.h"      // IR_H_*, IR_NUM_HANDLERS

/* The handlers of the words that are not instructions: handler-only names */
#define IR_OPERANDS IR_H_IR_OPERANDS
#include "pycore_feedback.h"    // _PyFbBlock, _PyFbHeader
#include "pycore_structs.h"     // _PyIRWord

/* The register IR (InternalDocs/interpreter.md).
 *
 * The first call of a code object lowers its stack bytecode to the IR: one
 * 64-bit word per instruction, which the code object keeps.  The interpreter
 * runs a copy of them.
 *
 *      63      52 51      40 39      28 27      16 15       0
 *     +----------+----------+----------+----------+----------+
 *     |    D     |    C     |    B     |    A     |  handler |
 *     +----------+----------+----------+----------+----------+
 *
 * The handler of an instruction that has an opcode is that opcode.  The
 * handlers of the IR only (Jump.Trailing, BINARY_OP_ADD, ...) take the numbers
 * below 256 that no opcode holds, then continue from 256 (a
 * pseudo-instruction has no handler, so its number is free).
 * _PyIR_IsOnlyHandler tells them from the opcodes.  A, B, C and D are 12-bit fields,
 * and C and D together form a 24-bit field CD.  A field plays one of these
 * roles, which _PyIR_Formats gives per handler:
 *
 *     | Role | Contents                                                     |
 *     |------|--------------------------------------------------------------|
 *     | slot | an index into localsplus, 0 to IR_MAX_SLOTS - 1              |
 *     | fb   | an index into the feedback vector of the executing copy      |
 *     | imm  | the oparg: a count or a local in a 12-bit field, a constant  |
 *     |      | or name index in CD; for a jump the absolute word index of   |
 *     |      | its target in CD, and for FOR_ITER, SEND and the conditional |
 *     |      | register instructions the signed distance in words from the  |
 *     |      | next word to the target in D                                 |
 *
 * Slots are numbered as in localsplus, so locals, cells, free variables and
 * temporaries share one numbering; the temporaries take the slots from
 * co_nlocalsplus up, which the register CFG assigns (Python/regcfg/regcfg.c), and
 * the inputs of a window are consecutive.  A register-style instruction
 * names its first output (dst) and its inputs, bottom first, except that a
 * store names the object it stores into first and the value last.  A
 * window-style instruction names its dst, if it has one, and the slot of
 * its deepest input (base), and binds the rest by offset.
 *
 * The oparg of an instruction that has a feedback entry lives in a field of
 * the word (the name of LOAD_GLOBAL in CD, that of LOAD_ATTR, STORE_ATTR and
 * LOAD_SUPER_ATTR in D) unless no field is free: COMPARE_OP and CONTAINS_OP
 * keep their operation in the arg field of the entry, and the assembler
 * gives them entries before any other site.  The code object's feedback
 * table, which follows its words, holds it until the first call copies it
 * into the entry.  BINARY_OP has a handler per operation instead.  Entry 0
 * of every feedback vector is a header only, shared by the sites that get
 * no entry of their own; it never specialises and nothing but its header is
 * ever written.  No handler reads an operand from it, so no handler has a
 * second form for those sites; a COMPARE_OP or CONTAINS_OP that gets no
 * entry becomes CALL_INTRINSIC_2.
 *
 * Word indices are the offsets of the IR: f_lasti, the line table and the
 * exception table count words.
 */

#define IR_FIELD_MAX    0xFFF       // the largest value of a 12-bit field
#define IR_CD_MAX       0xFFFFFF    // and of CD
/* A frame has at most this many slots, so a slot field is 0 to 4094. */
#define IR_MAX_SLOTS    IR_FIELD_MAX
/* The dst field of a word whose result nothing reads (_PyIR_HasDst()), where
 * a CALL; POP_TOP pair took two words: outside the slot range.  The executing
 * copy of the code replaces it with the frame's discard slot (_PyCodeExec),
 * so no handler tests for it. */
#define IR_NO_DST       IR_FIELD_MAX

/* A private native transfer target receives an owned value instead of a word.
 * The target, rather than a runtime tag, defines the payload's meaning. */
typedef uint64_t _PyIRPayload;

/* A target in a 12-bit field is a signed distance in words from the next
 * word, -2048 to 2047.  FOR_ITER and SEND reach at most IR_MAX_FORWARD, the
 * non-negative half (2^11 - 1), and the assembler relaxes a loop whose exit
 * is further away.  */
#define IR_MAX_FORWARD  2047
#define IR_MIN_DISTANCE (-2048)

/* The 16-bit handler field holds the handler id in its low IR_HANDLER_BITS
 * bits and per-site flags in the rest (IR_FLAGS_MASK).  Dispatch indexes the
 * table with the id alone, and a handler tests its flags in ir_word, so one
 * handler serves every variant of a site that a flag distinguishes.
 * Specialisation and instrumentation rewrite the id and keep the flags. */
#define IR_HANDLER_BITS 9
#define IR_HANDLER_MASK ((1 << IR_HANDLER_BITS) - 1)
#define IR_FLAGS_MASK   (0xFFFF & ~IR_HANDLER_MASK)
static_assert(IR_NUM_HANDLERS <= IR_HANDLER_MASK + 1,
              "handler ids must fit in IR_HANDLER_BITS");

#define IR_HANDLER(W)   ((int)((W) & IR_HANDLER_MASK))

/* The id of the switch word: the last id the field holds, which no arm or
 * word kind takes.  No code object's words hold it.  A frame that must go on
 * in the other compilation of the evaluator (Python/ceval_observing.c) is
 * sent to a static word with this id, and the real word is kept with the
 * frame (_PyEval_SwitchLoop). */
#define IR_H_SWITCH IR_HANDLER_MASK
static_assert(IR_NUM_HANDLERS <= IR_H_SWITCH,
              "the switch word's id is free");
#define IR_FLAGS(W)     ((int)((W) & IR_FLAGS_MASK))

/* Slot-class flags: field X of the word names a local, a cell or a free
 * variable, a slot below co_nlocalsplus, rather than a temporary.  They
 * depend only on the fields and co_nlocalsplus, so the executing copy
 * derives them (_PyIR_ExecLocalFlags()) and the code object's words, which
 * the .pyc holds, never carry them.  A word that discards its result names
 * IR_NO_DST; the executing copy names the frame's discard slot instead, and
 * flags it like a local. */
#define IR_F_LOCAL_A    (1 << 9)
#define IR_F_LOCAL_B    (1 << 10)
#define IR_F_LOCAL_C    (1 << 11)
#define IR_F_LOCAL_D    (1 << 12)
#define IR_F_LOCAL_MASK (IR_F_LOCAL_A | IR_F_LOCAL_B | IR_F_LOCAL_C | IR_F_LOCAL_D)
static_assert(IR_F_LOCAL_A == 1 << 9 && IR_F_LOCAL_MASK == 15 << 9,
              "_PyIR_LocalsArm() (pycore_ir_metadata.h) reads bits 9-12");

/* Call-role flags of a call-family word, which the code object's words and
 * the .pyc carry.  IR_F_NO_SELF, on CALL and CALL_KW: the call has no self
 * operand (the compiler proved it NULL), so operand 0 is its first argument.
 * IR_F_NO_KW, on CALL_FUNCTION_EX: it has no kwargs operand.  A handler of
 * the family reads them from its word, so specialisation and instrumentation
 * keep them by keeping the flags (_PyIRFormat.word_flags). */
#define IR_F_NO_SELF    (1 << 13)
/* The kind of a CALL_KW or CALL_FUNCTION_EX word, for the readers that
 * decode a call word without its handler.  IR_F_KW marks CALL_KW, whose
 * last operand is the names.  IR_F_EX marks CALL_FUNCTION_EX, which has no
 * self operand: both bits 14 and 15, which no other word carries together.
 * On an EX word, bit 13 is IR_F_NO_KW.
 *
 * IR_F_UNINTERRUPTED, on CALL: the call does not poll for signals and
 * collection when it returns.  The translator sets it on the call that
 * follows a special-method lookup, so that `with` enters its body before a
 * pending event runs (the Interrupt operand of the Call family).  It is bit
 * 15 alone. */
#define IR_F_KW         (1 << 14)
#define IR_F_UNINTERRUPTED (1 << 15)
#define IR_F_EX         (IR_F_KW | IR_F_UNINTERRUPTED)
#define IR_F_NO_KW      (1 << 13)
#define IR_IS_EX_WORD(W) (((W) & IR_F_EX) == IR_F_EX)
#define IR_IS_KW_WORD(W) (((W) & IR_F_EX) == IR_F_KW)
#define IR_F_CALL_ROLES (IR_F_NO_SELF | IR_F_KW | IR_F_EX)

/* What a native call owes, on the head of a call-family word, which the
 * executing copy derives from the fields and co_nlocalsplus
 * (_PyIR_ExecCallFlags()) and the code object's words never carry.  The call's
 * count and feedback offset, fields C and D, are no slots, so the slot-class
 * flags of those fields are free on a head.  A native call stores its result
 * in dst before it releases anything, so what it owes is a temporary other
 * than dst, whose old owner the store displaces:
 *   IR_F_CALL_OWES_CALLABLE  the callable is such a temporary;
 *   IR_F_CALL_OWES_OPERANDS  some operand that names a slot is.
 * A call that names only locals owes its operands nothing, and its release
 * pass does not read them. */
#define IR_F_CALL_OWES_CALLABLE IR_F_LOCAL_C
#define IR_F_CALL_OWES_OPERANDS IR_F_LOCAL_D
/* Operand words (pyjit/design/proposals/operand-calls80.md section 1).  Every
 * member of the CALL, CALL_KW and CALL_FUNCTION_EX families is a head word
 * followed by ceil(n / 4) words with handler IR_OPERANDS, where n is the
 * head's C field: fields A to D of operand word i name operands 4i to 4i + 3,
 * and an unused field holds IR_FIELD_MAX.  The head's A is the dst, B the
 * callable and D the feedback offset.  The operands are
 *
 *   CALL         the self slot (unless IR_F_NO_SELF), then the arguments;
 *   CALL_KW      the same, then the keyword values, then the index in
 *                co_consts of the tuple of their names (not a slot);
 *   CALL_FUNCTION_EX
 *                the positional iterable or tuple, then the kwargs mapping
 *                unless IR_F_NO_KW.
 *
 * A slot below co_nlocalsplus is a borrowed local, any other a temporary that
 * the call owns.  Those words are part of the call's instruction: a jump never
 * targets one and no handler is dispatched on one. */
#define IR_OPERANDS_PER_WORD 4

#define IR_A(W)         ((uint32_t)((W) >> 16) & IR_FIELD_MAX)
#define IR_B(W)         ((uint32_t)((W) >> 28) & IR_FIELD_MAX)
#define IR_C(W)         ((uint32_t)((W) >> 40) & IR_FIELD_MAX)
#define IR_D(W)         ((uint32_t)((W) >> 52))
#define IR_CD(W)        ((uint32_t)((W) >> 40))
#define IR_AB(W)        ((uint32_t)((W) >> 16) & IR_CD_MAX)
#define IR_BC(W)        ((uint32_t)((W) >> 28) & IR_CD_MAX)
/* D as a signed distance */
#define IR_DS(W)        ((int)(IR_D(W) ^ 0x800) - 0x800)

#define IR_WORD(H, A, B, C, D) \
    ((_PyIRWord)(uint16_t)(H) | (_PyIRWord)((A) & IR_FIELD_MAX) << 16 | \
     (_PyIRWord)((B) & IR_FIELD_MAX) << 28 | \
     (_PyIRWord)((C) & IR_FIELD_MAX) << 40 | \
     (_PyIRWord)((D) & IR_FIELD_MAX) << 52)

/* The fb field counts 8-byte units up toward entry 0, the shared header,
 * whose field is IR_FB_SHARED: the entry is at entry 0 - (IR_FB_SHARED - fb)
 * * 8, with no table.  The entries precede the words in the executing copy
 * (so a frame finds them from word 0 alone), and each kind takes its own size
 * (pycore_feedback.h); the last entry ends where entry 0 begins.  A site with
 * no entry of its own holds IR_FB_SHARED.  The vector has IR_FB_FIRST_UNIT
 * units for entry 0, and an entry begins by field 0, so it is at most 32 KB. */
#define IR_FB_UNIT_SHIFT    3
#define IR_FB_FIRST_UNIT    2
#define IR_FB_UNITS_MAX     4096
#define IR_FB_SHARED        IR_FIELD_MAX

/* Field roles; source k of a register instruction is _PyIR_ROLE_SRC + k, and
 * its home group's part 0 is the home of its GROUP field (part i is that
 * home plus i).  A translator's row (Include/internal/pycore_regcfg.h) gives
 * the base of a window role GROUP.  A field that holds the oparg has role IMM, or one of the slot roles when
 * the oparg names a slot below co_nlocalsplus that the handler reads or
 * writes itself (_PyIR_RoleIsImm()). */
enum {
    _PyIR_ROLE_NONE,
    _PyIR_ROLE_DST,
    _PyIR_ROLE_GROUP,
    _PyIR_ROLE_FB,
    _PyIR_ROLE_IMM,
    _PyIR_ROLE_LOCAL_IN,    // reads the local, which keeps its value
    _PyIR_ROLE_LOCAL_OUT,   // writes the local, releasing its old value
    _PyIR_ROLE_LOCAL_CLEAR, // leaves the local NULL, releasing its old
                            // value (DELETE_FAST)
    _PyIR_ROLE_LOCAL_MOVE,  // leaves the local NULL; its old value moves to
                            // an output (LOAD_FAST_AND_CLEAR)
    _PyIR_ROLE_CELL,        // reads the cell or free variable in the slot
    _PyIR_ROLE_COUNT,       // the length of a span operand
    _PyIR_ROLE_ELEMENT,     // an element of the word's spans
    _PyIR_ROLE_SRC,
};

static inline int
_PyIR_RoleIsImm(int role)
{
    return role >= _PyIR_ROLE_IMM && role <= _PyIR_ROLE_CELL;
}

/* Where a format keeps its oparg and its feedback index. */
enum {
    _PyIR_LOC_NONE,
    _PyIR_LOC_A,
    _PyIR_LOC_B,
    _PyIR_LOC_C,
    _PyIR_LOC_D,
    _PyIR_LOC_CD,       // C and D, 24 bits
    _PyIR_LOC_AB,       // A and B, 24 bits
    _PyIR_LOC_FBARG,    // the oparg, in the arg field of the feedback entry
    _PyIR_LOC_BC,       // B and C, 24 bits
    _PyIR_LOC_ABC,      // A, B and C low byte, 32 bits
};

/* _PyIRFormat.flags: the format, shared by a family and the IR-only
 * handlers named after a member.  What a flag says holds
 * for a word of the format whichever of them runs.  The translator's rows
 * (Include/internal/pycore_regcfg.h) have flags of their own in the bits
 * that are free here: 0x2, 0x10, 0x40, 0x800. */
#define _PyIR_VALID         0x1     // the handler exists
#define _PyIR_JUMPS         0x4     // the oparg is the absolute target in
                                    // words, in CD
#define _PyIR_FORWARD       0x8     // the oparg is a signed distance in
                                    // words from the next word, in D
#define _PyIR_RUNS_CODE     0x80    // a member may run Python code, which may
                                    // rebind a local through frame.f_locals
#define _PyIR_JUMP_ALWAYS   0x100   // a jump with one successor, its target;
                                    // other jumps also go to the next word
#define _PyIR_NAMES_TARGET  0x200   // the oparg names a word for monitoring
                                    // only, which control never reaches
                                    // (END_ASYNC_FOR names its END_SEND)
#define _PyIR_GROUP_OUT     0x400   // the word defines its home group
                                    // and does not read it (Out<G>)
#define _PyIR_VACANT_SPAN   0x1000  // the elements of the word's span may be
                                    // vacant when it reads them (Retire)

/* _PyIRFormat.effects: what the handler itself may do, a projection of its
 * arm's declaration (Python/register_ops): the effects it declares, the
 * transfers it has, or a field of its format. */
#define _PyIR_RAISES        0x1     // may raise: an error exit, or Python
                                    // that it runs (a callee, a throw()
                                    // into a yield) raises at its word
#define _PyIR_ESCAPES       0x2     // may run Python, its own or a finalizer
#define _PyIR_RUNS_PYTHON   0x4     // escapes, or fires a monitoring event;
                                    // the format's _PyIR_RUNS_CODE is the
                                    // union over its handlers
#define _PyIR_DEOPTS        0x8     // may deoptimise: to the family head, and
                                    // in BINARY_OP's family to the handler of
                                    // the operation that the entry records
#define _PyIR_SUSPENDS      0x10    // suspends its frame (a generator's)
#define _PyIR_PUSHES_FRAME  0x20    // may push a Python frame and run it
#define _PyIR_POLLS         0x40    // polls the eval breaker
#define _PyIR_PURE          0x100   // annotated pure (HAS_PURE_FLAG)
#define _PyIR_SPECIALIZES   0x200   // a generic handler whose entry's
                                    // counter drives specialisation
#define _PyIR_LEARNED_ONLY  0x1000  // requires a reached feedback nomination;
                                    // never admitted in a code image


/* Positively checked normal-edge ownership contracts. UNKNOWN deliberately
 * grants no logical initialization or ownership fact during NULL shadowing. */
enum {
    _PyIR_TRANSFER_UNKNOWN,
    _PyIR_TRANSFER_FRESH,
    _PyIR_TRANSFER_LOCAL_DUP,
    _PyIR_TRANSFER_LOCAL_MOVE,
    _PyIR_TRANSFER_LOCAL_STORE,
    _PyIR_TRANSFER_LOCAL_CLEAR,
    _PyIR_TRANSFER_RETIRE,
    _PyIR_TRANSFER_COPY,
    _PyIR_TRANSFER_SWAP,
    _PyIR_TRANSFER_PRESERVE,
    _PyIR_TRANSFER_EXIT,
};

/* _PyIRFormat.operands */
enum {
    _PyIR_OPERANDS_NONE,
    _PyIR_OPERANDS_CALL,
    _PyIR_OPERANDS_KW,
    _PyIR_OPERANDS_EX,
    _PyIR_OPERANDS_SPANS,   // span operands: counts and elements (below)
};

/* Whether a format's operand words are those of a call (calls80) */
#define _PyIR_CALL_SHAPED(OPERANDS) \
    ((OPERANDS) != _PyIR_OPERANDS_NONE && (OPERANDS) != _PyIR_OPERANDS_SPANS)

/* The instruction contract of a handler: the word format of a register
 * instruction.  Generated in pycore_ir_metadata.h from the families of
 * Python/register_ops by Tools/cases_generator/rop_generator.py, indexed by
 * handler; Python reads it through _opcode.get_ir_contract(). */
typedef struct _PyIRFormat {
    uint16_t flags;         // _PyIR_VALID, ...: the format
    uint16_t effects;       // _PyIR_RAISES, ...: the handler
    uint8_t roles[4];       // of fields A, B, C and D
    uint8_t imm;            // _PyIR_LOC_*
    uint8_t fb;             // _PyIR_LOC_*
    uint8_t target;         // _PyIR_LOC_*: where a register instruction keeps
                            // its jump target (FORWARD), or NONE: D
    uint8_t operands;       // _PyIR_OPERANDS_*: the words of the format have
                            // operand words after the head (a call)
    uint8_t fixed_words;    // the operand words after the head that a
                            // register instruction's encoding has (an arm)
    uint8_t fb_kind;        // _PyFbKind of the entry, where fb is a field
    uint8_t fb_size;        // the bytes of that entry's type, or 0
    uint8_t transfer_kind;  // checked normal-edge _PyIR_TRANSFER_* contract
    /* The homes a register instruction names (_PyIR_WordHomes): home h is
     * field h for h < 4, and part h - 3 of its home group for h = 4, 5. */
    uint8_t group;          // the parts of the GROUP operand, or 0
    uint8_t normal;         // bit e: an arm of the family takes edge e
    uint8_t vacant;         // bit h: home h may be NULL when the word reads it
    uint8_t committed;      // bit e: edge e publishes before its callbacks
    uint16_t word_flags;    // the canonical flags a word of the handler
                            // may carry: IR_F_CALL_ROLES or a subset
    uint32_t edges;         // _PyIR_HOME_* of home h after edge e, in the two
                            // bits at 2 * (_PyIR_HOMES * e + h)
    uint32_t events;        // bit e: the family's observer can fire event e
} _PyIRFormat;


#define _PyIR_HOMES 6
/* A home after a normal edge of the word */
enum {
    _PyIR_HOME_PRESERVE,    // untouched, or read and kept with its owner
    _PyIR_HOME_VACATE,      // its owner retired; the home is left NULL
    _PyIR_HOME_DEFINE,      // holds what the word published there
    _PyIR_HOME_UNKNOWN,     // the arms of the family leave it differently
};

/* "None" for a handler id or a stack opcode: 0 is a valid id of each */
#define _PyIR_NO_HANDLER 0xffff

/* The number of words of the instruction that starts with word: 1, or for
 * a call head 1 + ceil(n / 4).  Every walker over the words, of the code
 * object or of an executing copy, steps by it, and none keeps a length of
 * its own.  It reads the head's C field, which specialisation and
 * instrumentation keep. */
static inline int _PyIR_WordLength(_PyIRWord word);

#include "pycore_ir_metadata.h"

/* Whether word is a Start word (py.Start), word 0 of every code that the
 * translator lowers: a frame at it is unstarted, and running it writes the
 * header that follows from the code (Python/register_ops/resume.rop) */
static inline bool
_PyIR_IsStartWord(_PyIRWord word)
{
    return _PyIR_HandlerFamily[IR_HANDLER(word)] == IR_FAMILY_Start;
}

/* The words before the first that a frame runs when C builds it whole
 * (_PyFrame_InitializeExec): its Start word, if words have one (the static
 * words of the trampolines have none) */
static inline int
_PyIR_StartWords(const _PyIRWord *words)
{
    return _PyIR_IsStartWord(words[0]);
}

/* The signed distance in words from the next word that a word of a FORWARD
 * format holds.  The legacy formats keep it in D; a register instruction
 * keeps its target where its family's encoding puts it (fmt->target). */
static inline int
_PyIR_FormatDistance(const _PyIRFormat *fmt, _PyIRWord word)
{
    switch (fmt->target) {
        case _PyIR_LOC_A:
            return (int)(IR_A(word) ^ 0x800) - 0x800;
        case _PyIR_LOC_B:
            return (int)(IR_B(word) ^ 0x800) - 0x800;
        case _PyIR_LOC_C:
            return (int)(IR_C(word) ^ 0x800) - 0x800;
        case _PyIR_LOC_AB:
            return (int)(((uint32_t)(word >> 16) & 0xFFFFFF) ^ 0x800000) - 0x800000;
        case _PyIR_LOC_ABC:
            return (int)(int32_t)(uint32_t)(word >> 16);
        default:
            return IR_DS(word);
    }
}

/* Whether the word format has a destination home of its own (a group it
 * defines is not one): a result that nothing reads goes to the frame's
 * discard slot, and a destination may name a local */
static inline int
_PyIR_HasDst(const _PyIRFormat *fmt)
{
    for (int f = 0; f < 4; f++) {
        if (fmt->roles[f] == _PyIR_ROLE_DST) {
            return 1;
        }
    }
    return 0;
}

/* Zero-cost strongly-typed handles separating COUNT-encoded operand spans
 * from fixed-width GROUP home clusters. Passing a group handle to
 * _PyIR_SpanBoundsForHandle() (or a span handle to _PyIR_GroupBounds()) is
 * a C compile error. */
typedef struct {
    int ordinal;
} _PyIRSpanHandle;

typedef struct {
    int field;
} _PyIRGroupHandle;

static_assert(sizeof(_PyIRSpanHandle) == sizeof(int),
              "_PyIRSpanHandle must be a zero-cost int handle");
static_assert(sizeof(_PyIRGroupHandle) == sizeof(int),
              "_PyIRGroupHandle must be a zero-cost int handle");

static inline _PyIRSpanHandle
_PyIR_SpanHandle(int ordinal)
{
    return (_PyIRSpanHandle){ .ordinal = ordinal };
}

static inline uint8_t
_PyIR_RoleOf(const _PyIRFormat *fmt, int field)
{
    assert(field >= 0 && field < 4);
    return fmt->roles[field];
}

/* The field of the word format's GROUP operand, or -1 */
static inline int
_PyIR_GroupField(const _PyIRFormat *fmt)
{
    for (int f = 0; f < 4; f++) {
        if (fmt->roles[f] == _PyIR_ROLE_GROUP) {
            return f;
        }
    }
    return -1;
}

static inline _PyIRGroupHandle
_PyIR_GroupHandleOf(const _PyIRFormat *fmt)
{
    return (_PyIRGroupHandle){ .field = _PyIR_GroupField(fmt) };
}

static inline int
_PyIR_GroupHandleValid(_PyIRGroupHandle group)
{
    return group.field >= 0;
}

/* Whether words of the generic handler opcode specialise from their entry
 * (_PyIR_SPECIALIZES), so that instrumentation must keep their counter
 * from triggering. */
static inline int
_PyFb_HasEntry(int opcode)
{
    assert(opcode >= 0 && opcode < IR_NUM_HANDLERS);
    assert(_PyIR_Formats[opcode].flags & _PyIR_VALID);
    return (_PyIR_Formats[opcode].effects & _PyIR_SPECIALIZES) != 0;
}

/* The executing copy of a code object: PyCodeObject._co_exec.  The words of
 * the code object (co_words, which co_code returns as bytes) never change;
 * the first call copies them into one allocation laid out as
 *
 *     | entries | entry 0 | _PyFbBlock | _PyCodeExec | words |
 *
 * with a feedback vector (entries and entry 0, the shared header) set up
 * from the code object's feedback table, or none if the code has no entry.
 * The vector ends at the block, so entry 0 is a fixed distance before the
 * words and every entry is at a fixed offset from word 0 (_PyIR_FbEntry()).
 * Specialisation and instrumentation rewrite the handler id of the copy
 * only, so the code object's words are the generic handlers that both
 * restore.  The copy also carries the slot-class flags (IR_F_LOCAL_A..D),
 * derived from the fields, which the code object's words do not.  Frames keep
 * word 0 of the copy in ir_words, from which handlers index their jump
 * targets and feedback entries.  The free-threaded build shares one copy
 * between threads and does not specialise it. */
/* One immutable semantic plan owns normal-return certificates. */
typedef struct {
    uint32_t nsites;
    uint32_t flags;
    uint32_t sites[];
} _PyIRCodePlan;

#define _PyIR_PLAN_ALL_RETURNS 1u
#define _PyIR_PHASE_RANGE_NULLABLE 1u

typedef enum _PyIRHomeAuthority {
    _PyIR_HOME_NONE,
    _PyIR_HOME_MUST_READABLE,
    /* Explicit development adapter, never emitted by a code-plan builder. */
    _PyIR_HOME_NULL_CONTROL_READABLE,
} _PyIRHomeAuthority;

typedef struct {
    uint16_t begin, end;
    uint8_t flags, reserved;
} _PyIRPhaseRange;

static inline size_t
_PyIR_PlanSize(const _PyIRCodePlan *plan)
{
    return sizeof(*plan) + (size_t)plan->nsites * sizeof(uint32_t);
}

enum {
    _PyIR_RETIRE_NONE,
    _PyIR_RETIRE_NORMAL_RETURN,
    _PyIR_RETIRE_ERROR_UNWIND,
    _PyIR_RETIRE_HEAP_CLEAR,
    _PyIR_RETIRE_STAGED_FAILURE,
};

enum {
    _PyIR_SHADOW_UNCOVERED,
    _PyIR_SHADOW_EXACT,
    _PyIR_SHADOW_MISMATCH,
};


/* The most constant slots that a frame copies and clears in line, in pairs
 * (_PyFrame_Initialize(), _PyFrame_ClearSlots()); a block of more is copied
 * and cleared by a call. */
#define IR_CONST_IMAGE_MAX 8

/* Lexical IR scope kinds emitted by regcfg into _PyCodeIR.scopes.
 * Extensible for HANDLER / WITH / FOR scopes; allocated only when a code
 * object has scopes (NULL / nscopes == 0 for functions without scopes). */
typedef enum {
    _PyIR_SCOPE_SAVE_LOCAL = 0,
    _PyIR_SCOPE_HANDLER    = 1,
    _PyIR_SCOPE_WITH       = 2,
    _PyIR_SCOPE_FOR        = 3,
} _PyIRScopeKind;

#define _PyIR_NO_SCOPE          UINT16_MAX
#define _PyIR_SCOPE_F_CLEANUP   1u  /* exception-cleanup fragment of scope */
#define _PyIR_SCOPE_F_AMBIGUOUS 2u  /* malformed/ambiguous scope state in range */

typedef struct _PyIRScope {
    uint32_t start_word;   /* inclusive assembled IR word where scope is active */
    uint32_t end_word;     /* exclusive assembled IR word where scope ends */
    uint16_t parent;       /* enclosing scope index in scopes[], or _PyIR_NO_SCOPE */
    uint16_t local_slot;   /* SAVE_LOCAL: outer local slot saved/restored */
    uint16_t save_reg;     /* SAVE_LOCAL: physical frame slot holding saved value */
    uint8_t  kind;         /* _PyIRScopeKind */
    uint8_t  flags;        /* _PyIR_SCOPE_F_* */
} _PyIRScope;

static_assert(sizeof(_PyIRScope) == 16,
              "_PyIRScope must pack tightly into 16 bytes");

/* The register IR of a code object, lowered from its stack bytecode (co_code)
 * at the first call by _PyIR_LowerCode() and immutable after.  Its words are
 * the pristine template that the executing copy (_PyCodeExec) is made from.
 * The arrays follow the struct in one allocation.
 *
 * Slots are numbered [locals, cells, frees, constant homes, discard,
 * temporaries]: co_nlocalsplus and co_localsplusnames are the stack code's,
 * and the IR adds the constant homes and the discard slot after them.  nfixed
 * counts the slots below the temporaries, nslots all of them. */
typedef struct _PyCodeIR {
    uint32_t nwords;
    uint32_t nfixed;
    uint32_t nslots;
    uint32_t first_traceable;   // word index of the entry RESUME
    uint32_t flags;             // _PyIR_CODE_*
    uint32_t nfeedback;         // feedback entries, entry 0 included, or 0
    uint32_t nconst;            // constant slots, from const_first
    uint32_t const_first;
    uint32_t nexceptions;       // bytes of exceptions
    uint32_t nrecords;
    uint32_t nbytes;            // of the allocation
    _PyIRWord *words;
    /* Optional pre-baked executing words (for static frozen IR), or NULL */
    const _PyIRWord *exec_words;
    /* The value of each constant slot: an inline scalar or an immortal
     * object, which needs no owner */
    PyValueBorrow *const_values;
    /* The code-unit offset in co_code of the stack instruction that each
     * word stands for, non-decreasing. */
    uint32_t *pcmap;
    uint32_t *fbinit;           // per feedback entry, see _PyIR_FBINIT()
    /* The exception table in word units, upstream's encoding */
    uint8_t *exceptions;
    /* nrecords encoded recovery events (_PyIRSemantic_EncodeEvent()), and the
     * position of each (_PyIRPositions_EncodeEvent()) */
    uint8_t *records;
    uint8_t *positions;
    /* The ingress recipes of exceptional edges, which an exception entry
     * and a recovery event name by index + 1 (0: none).  A recipe is a
     * count n, then n pairs of a source slot and the home of a handler's
     * parameter: the unwinder takes every source, then puts each in its
     * home, releasing what the home held. */
    int32_t *recipes;
    uint32_t nrecipes;          // int32 entries of recipes
    /* Structured lexical scopes (e.g. SaveLocal comprehension ranges),
     * pre-order sorted (parent < idx when parent != _PyIR_NO_SCOPE).
     * NULL with nscopes == 0 when the code object has no scopes. */
    _PyIRScope *scopes;
    uint32_t nscopes;
    /* Out-of-line co_consts indices for CallKw sites whose kwnames constant
     * index >= IR_FIELD_MAX (4095), sorted by head word index.  NULL with
     * nwide_kwnames == 0 when all CallKw sites fit in 12 bits. */
    struct _PyIRWideKwNames {
        uint32_t word;
        uint32_t const_idx;
    } *wide_kwnames;
    uint32_t nwide_kwnames;
} _PyCodeIR;

static inline bool
_PyIRScope_Contains(const _PyIRScope *s, uint32_t word)
{
    return s->start_word <= word && word < s->end_word;
}

static inline bool
_PyIRScope_HasActiveSaveLocal(const _PyCodeIR *ir, uint32_t word)
{
    for (uint32_t i = 0; i < ir->nscopes; i++) {
        const _PyIRScope *s = &ir->scopes[i];
        if (s->kind == _PyIR_SCOPE_SAVE_LOCAL && _PyIRScope_Contains(s, word)) {
            return true;
        }
    }
    return false;
}

static inline bool
_PyIRScope_IsAmbiguous(const _PyCodeIR *ir, uint32_t word)
{
    for (uint32_t i = 0; i < ir->nscopes; i++) {
        const _PyIRScope *s = &ir->scopes[i];
        if ((s->flags & _PyIR_SCOPE_F_AMBIGUOUS) && _PyIRScope_Contains(s, word)) {
            return true;
        }
    }
    return false;
}

/* The compiler proved that reads of the empty **kwargs binding materialize it */
#define _PyIR_CODE_VIRTUAL_KWARGS 1
/* Lowered with _PyJIT_LOWER_FAST (skipped optional RegCFG passes / ConstSlots) */
#define _PyIR_CODE_FAST_LOWERED   2
/* Static read-only IR embedded in the binary (never freed by _PyIR_Free()) */
#define _PyIR_CODE_STATIC         4
/* Pre-baked executing words contain a Jump.Warm or Jump.Poll backedge */
#define _PyIR_CODE_HAS_LOOP       8

struct _PyTraceEntry;
struct MJCallPatchSite;

/* Per-code Method-JIT lifecycle state (embedded directly on _PyCodeExec so
 * policy state lives and dies with its execution image — zero hash-table
 * evictions and zero recycled-pointer corruption). */
typedef enum {
    _PyJIT_STATE_COUNTING = 0, /* warming up before initial or repair compile */
    _PyJIT_STATE_COMPILED = 1, /* live compiled unit published */
    _PyJIT_STATE_PARKED   = 2, /* repair budget exhausted; unit stays published */
    _PyJIT_STATE_DEAD     = 3, /* compiler refused / uncompilable permanently */
} _PyJitExecLifecycleState;

/* _PyJitExecState.flags bitmask */
#define _PyJIT_EXEC_F_ESTIMATED      1u /* est_blocks computed via EstimateCompile */
#define _PyJIT_EXEC_F_DISABLE_INLINE 2u /* step 3: disable callee inlining on caller */

typedef struct _PyJitExecState {
    uint8_t  state;                /* _PyJitExecLifecycleState */
    uint8_t  flags;                /* _PyJIT_EXEC_F_* */
    uint8_t  repair_step;          /* 0:init, 1:feedback, 2:generic, 3:no_inline, 4:parked */
    uint8_t  maturity_delays;      /* feedback-maturity extensions granted (max 2) */
    uint8_t  inlined_miss_repairs; /* bounded inlined-callee miss repairs */
    uint8_t  _pad;
    uint16_t est_blocks;           /* pre-expansion predicted_blocks */
    uint16_t last_blocks;          /* post-expansion blocks from last compile */
    uint16_t _pad2;
    uint32_t last_compile_us;      /* last compile duration (microseconds) */
    uint32_t threshold;            /* linear payback admission threshold */
    uint32_t repair_credit;        /* weighted miss/divert/interpret repair evidence */
    uint32_t feedback_changes;     /* total feedback transitions observed */
    uint32_t last_fb_heat;         /* jit_heat at most recent feedback transition */
    uint32_t last_fb_changes;      /* feedback_changes snapshot at last maturity check */
    uint32_t last_interp_word_p1;  /* last interpret-repaired word + 1 (0 = none) */
} _PyJitExecState;

typedef struct _PyCodeExec {
    _PyIRWord *words;
    /* The code object whose executing copy this is, which owns it */
    PyCodeObject *code;
    _PyCodeExecLink registry;
    /* The constant slots (CO_FAST_CONST), which are consecutive: nconst of
     * them from const_first, and the discard slot follows.  A code with no
     * constant has const_first at the discard slot.  const_image holds the
     * PyValue of each constant, which a frame copies into its slots and does
     * not own: co_consts keeps the constants alive, and the frame holds the
     * code.  The image is padded with a NULL to an even count, because the
     * copy takes two slots at a time: an odd count writes the discard slot,
     * which is NULL at the push. */
    const PyValueBorrow *const_image;
    /* The bind plan of the last call of this code that has no keyword and
     * whose site holds no plan (_PyBindPlan_ForCall()), and the shape it was
     * made for, or 0.  A plan follows from the code and the shape alone, so
     * it lasts as long as the code. */
    _PyBindPlan call_plan;
    uint32_t nwords;
    uint16_t const_first;
    uint16_t nconst;
    uint64_t call_plan_shape;
    /* What monitoring observes at each word (_PyIR_OBSERVE_*), which the
     * observing evaluator tests before it runs the word, or NULL while
     * nothing is observed.  Owned by the copy; monitoring writes it
     * (Python/instrumentation.c) and never rewrites a word. */
    uint8_t *observe;
    /* The baseline JIT (Include/internal/pycore_jit.h): the newest unit
     * compiled from these words, valid or not, which chains the older ones;
     * the entry table of that unit while it is valid, else NULL, through
     * which every frame switch to these words goes (Python/jit/core/jit.c, publish());
     * the warm-up events since the last compile attempt, or since the unit
     * went stale; the compiles; the recompiles that changed words asked
     * for; and those that words newly missing in compiled code asked for. */
    struct _PyJitUnit *jit_unit;
    const void *const *jit_entries;
    /* Direct Start.Frame word-0 entry mirrored from jit_unit while published,
     * unobstructed, CO_OPTIMIZED, rejoinable at word 0, and words[0] is
     * Start.Frame; else NULL. Collapses the 4-hop rejoin_bits check in
     * _PyEval_VectorValue to a single pointer load. */
    const void *jit_entry0;
    /* Direct native call/ret entry points mirrored from jit_unit while
     * published, else NULL (Python/jit/core/jit.c). */
    const void *jit_fast_entry;
    const void *jit_fast_entry_tuple2;
    const void *jit_leaf_entry;
    uint8_t jit_leaf_pure;
    /* 1 if words[] contains Jump.Warm or Jump.Poll (computed once in make_exec) */
    uint8_t jit_has_loop;
    /* 1 if registered in main interpreter's live-exec table (Python/jit/method/jit.c) */
    uint8_t jit_live_tracked;
    /* Doubly-linked list of monomorphic direct call-site patches targeting
     * this exec's native entry points (Python/jit/method/jit.c). */
    struct MJCallPatchSite *jit_call_sites;
    /* Intrusive per-code chain of trace-manager backedge entries
     * (_PyTraceEntry.code_next, Python/jit/trace/api/jit_trace.h). */
    struct _PyTraceEntry *trace_entries;
    /* Cached interpreter-local 64-bit policy generation
     * (interp->ceval.jit_policy_gen) so _PyJit_TryEnter stays on its inline
     * fast path across waiting intervals without 32-bit wraparound collision. */
    uint64_t jit_policy_gen;
    uint32_t jit_heat;
    int32_t jit_tier2_countdown;
    uint8_t jit_compiles;
    uint8_t jit_deopts;
    uint8_t jit_miss_recompiles;
    /* _PyTRACE_F_* (Python/jit/trace/api/jit_trace.h) */
    uint8_t trace_flags;
    /* Lowering lifecycle flags (_PyEXEC_F_*) */
    uint8_t jit_lower_flags;
    /* Advisory saturating count (0..64) of compiled <-> interpreted EXIT_SWITCH
     * boundary crossings into this uncompiled code object, updated via
     * _PyJitPolicy_NoteSwitchBoundary() from _PyEval_JitDispatchInterp(). */
    uint8_t jit_switch_boundary;
    uint8_t _jit_pad[2];
    /* Unpublished frames currently binding against this FAST execution image.
     * While nonzero, _PyCode_TryUpgradeToOpt must not replace this image. */
    uint32_t jit_pending_frames;
    uint32_t jit_eff_warmup;
    /* Embedded per-code Method-JIT admission, maturity, and 4-state repair state. */
    _PyJitExecState jit_state;
    /* Retired FAST execution image(s) retained until code_dealloc
     * (_PyCode_ClearExec) so no frame pointer into ir_words can dangle. */
    struct _PyCodeExec *retired_exec;
    _PyCodeIR *retired_ir;
    /* Bitmask of post-yield Resume word indices (w < 64) that have executed
     * uninstrumented, mirroring upstream's RESUME -> RESUME_CHECK quickening.
     * Word indices >= 64 spill into resume_quickened_ext (allocated lazily). */
    uint64_t resume_quickened_mask;
    uint8_t *resume_quickened_ext;
    /* Lazily computed canonical OPT INSTRUCTION emission counts per FAST word
     * (NULL until PY_MONITORING_EVENT_INSTRUCTION instruments a FAST image). */
    uint8_t *opt_instr_mask;
    uint32_t first_traceable;   // word index of the entry RESUME
    uint32_t nfixed;        // slots below the temporaries, which IR_IS_LOCAL() reads
} _PyCodeExec;

#define _PyEXEC_F_FAST_LOWERED  1u  /* lowered with _PyJIT_LOWER_FAST */
#define _PyEXEC_F_FAST_PINNED   2u  /* pinned (frame/observe/compiled): do not replace exec */
#define _PyEXEC_F_OPT_UPGRADE   4u  /* warm enough to upgrade from FAST to OPT at next entry */

/* Explicit execution-image lifecycle API.
 * Under Py_GIL_DISABLED, FAST->OPT upgrades are disabled, so these helpers are
 * no-ops with zero unsynchronized RMW on shared execution-image metadata. */
static inline void
_PyCode_PinExecImage(_PyCodeExec *exec)
{
#ifndef Py_GIL_DISABLED
    if (exec != NULL && (exec->jit_lower_flags & _PyEXEC_F_FAST_LOWERED) != 0) {
        exec->jit_lower_flags |= _PyEXEC_F_FAST_PINNED;
        exec->jit_lower_flags &= (uint8_t)~_PyEXEC_F_OPT_UPGRADE;
    }
#else
    (void)exec;
#endif
}

static inline void
_PyCode_BeginPendingExec(_PyCodeExec *exec)
{
#ifndef Py_GIL_DISABLED
    if (exec != NULL && (exec->jit_lower_flags & _PyEXEC_F_FAST_LOWERED) != 0) {
        exec->jit_pending_frames++;
    }
#else
    (void)exec;
#endif
}

static inline void
_PyCode_EndPendingExec(_PyCodeExec *exec)
{
#ifndef Py_GIL_DISABLED
    if (exec != NULL && (exec->jit_lower_flags & _PyEXEC_F_FAST_LOWERED) != 0) {
        assert(exec->jit_pending_frames > 0);
        exec->jit_pending_frames--;
    }
#else
    (void)exec;
#endif
}

/* Whether exec is a live, non-replaceable execution image whose words, slot
 * count, and direct-entry metadata are safe to bake into compiled code or
 * call-site caches (i.e. not an unpinned FAST-lowered image that
 * _PyCode_TryUpgradeToOpt may still replace). */
static inline bool
_PyCodeExec_IsStable(const _PyCodeExec *exec)
{
    return exec != NULL &&
        exec->code != NULL &&
        exec->code->_co_exec == exec &&
        exec->words != NULL &&
        (exec->jit_lower_flags &
         (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED)) !=
            _PyEXEC_F_FAST_LOWERED;
}

/* Record a compiled <-> interpreted EXIT_SWITCH boundary crossing on an
 * uncompiled _PyCodeExec (hooked from _PyEval_JitDispatchInterp when
 * frame->owner != FRAME_OWNED_BY_INTERPRETER). Saturates at 64 so steady
 * state performs a single relaxed read with zero cache-line dirtying. */
static inline void
_PyJitPolicy_NoteSwitchBoundary(_PyCodeExec *exec)
{
    if (exec != NULL) {
        uint8_t cur = FT_ATOMIC_LOAD_UINT8_RELAXED(exec->jit_switch_boundary);
        if (cur < 64u) {
            uint8_t next = (uint8_t)(cur + 1u);
            FT_ATOMIC_STORE_UINT8_RELAXED(exec->jit_switch_boundary, next);
            /* Crossing 16 switches enables 2x compiled-caller boundary credit;
             * clear cached policy_gen once so _PyJit_TryEnter re-evaluates. */
            if (next == 16u) {
                exec->jit_policy_gen = 0ULL;
            }
        }
    }
}

/* Record a specialization/feedback transition on exec so V8/Warp-style
 * feedback-maturity gating delays compilation if feedback mutated near the
 * end of the warmup window. */
static inline void
_PyJitPolicy_NoteFeedbackChange(_PyCodeExec *exec)
{
    if (exec != NULL) {
        exec->jit_state.feedback_changes++;
        exec->jit_state.last_fb_heat = exec->jit_heat;
    }
}

/* The bits of _PyCodeExec.observe: the word's LINE and INSTRUCTION events
 * run before it, and its family's observer runs it in place of its own arm
 * (_PyIR_ObservingHandler): a tool listens there for an event of the
 * family, or a source edge of LINE needs the branch's observer. */
#define _PyIR_OBSERVE_LINE          1
#define _PyIR_OBSERVE_INSTRUCTION   2
#define _PyIR_OBSERVE_EVENTS        4

/* The feedback table of a code object, which follows its words: per entry, a
 * word of the kind (4 bits), the field of the entry (12 bits, see
 * IR_FB_SHARED) and its arg (16 bits): the operation of COMPARE_OP,
 * CONTAINS_OP and BINARY_OP, the only operands that live in an entry.  Entry
 * 0 (field IR_FB_SHARED) comes first; the others follow in order of address,
 * so of field.  An entry ends where the next begins, and the last where
 * entry 0 does; the arg of entry 0 is the number of units of the vector,
 * entry 0 included. */
#define _PyIR_FBINIT(KIND, FIELD, ARG) \
    ((uint32_t)(KIND) << 28 | (uint32_t)(FIELD) << 16 | (uint32_t)(ARG))
#define _PyIR_FBINIT_KIND(V)     ((int)((V) >> 28))
#define _PyIR_FBINIT_FIELD(V)    ((uint32_t)((V) >> 16) & IR_FIELD_MAX)
/* The entry's distance in units before entry 0: negative, 0 for entry 0 */
#define _PyIR_FBINIT_UNIT(V)     ((int)_PyIR_FBINIT_FIELD(V) - IR_FB_SHARED)
#define _PyIR_FBINIT_ARG(V)      ((uint32_t)(V) & 0xFFFF)

/* The register IR of co and its executing copy, made if this is the first
 * call, or NULL with an exception set (RuntimeError for a stack code that the
 * IR cannot hold).  Everything that needs the IR of code that has not run
 * calls one of these; the accessors below assert that it exists. */
PyAPI_FUNC(_PyCodeExec *) _PyCode_GetExec(PyCodeObject *co);
/* Best-effort pre-lower a Python callable and a bounded graph of helper
 * functions it references (via globals, closures, defaults, nested code
 * constants, or owner_type MRO) so finalizers and weakref callbacks execute
 * cleanly on first invocation under memory exhaustion without disturbing lazy
 * lowering for ordinary code objects. */
extern void _PyCode_PrelowerCallableGraph(PyObject *callable,
                                          PyTypeObject *owner_type);
/* Lazily upgrade a cold FAST-lowered CO_OPTIMIZED code object to full OPT
 * RegCFG lowering when safe (no live frames, no cached callers, not pinned). */
extern _PyCodeExec *_PyCode_TryUpgradeToOpt(PyInterpreterState *interp,
                                            PyCodeObject *co);
extern void _PyCode_RequestOptUpgradeAll(PyInterpreterState *interp);
extern void _PyCode_MarkResumeQuickenedWord(_PyCodeExec *exec, uint32_t idx);
extern void _PyCode_ClearResumeQuickenedWord(_PyCodeExec *exec, uint32_t idx);
extern void _PyCode_MarkResumeQuickenedSlow(PyThreadState *tstate,
                                            _PyCodeExec *exec,
                                            uint32_t idx);
extern bool _PyCode_ResumeWasQuickened(const _PyCodeExec *exec, uint32_t idx);
extern const uint8_t *_PyCode_GetOptInstrMask(PyCodeObject *co, _PyCodeExec *exec);

static inline void
_PyCode_MaybeMarkResumeQuickenedAt(PyThreadState *tstate,
                                   _PyIRWord *ir_words,
                                   _PyIRWord *ip)
{
    _PyCodeExec *exec = (_PyCodeExec *)ir_words - 1;
    if (ip <= ir_words + exec->first_traceable) {
        return;
    }
    uint32_t idx = (uint32_t)(ip - ir_words);
    if (idx >= exec->nwords) {
        return;
    }
    if (idx < 64) {
        uint64_t bit = 1ULL << idx;
        if (!Py_UNLIKELY((FT_ATOMIC_LOAD_UINT64_RELAXED(exec->resume_quickened_mask) & bit) == 0)) {
            return;
        }
    }
    _PyCode_MarkResumeQuickenedSlow(tstate, exec, idx);
}

/* The exec registry (PyInterpreterState.code_execs) */
extern void _PyIR_InitExecRegistry(PyInterpreterState *interp);
extern void _PyIR_FiniExecRegistry(PyInterpreterState *interp);
/* A PEP 523 hook was installed: every word of an `in_place` arm runs its
 * family's generic arm */
extern void _PyIR_DespecializeInPlace(PyInterpreterState *interp);
extern void _PyIR_SetStartWord(_PyCodeExec *exec, PyInterpreterState *interp);
extern void _PyIR_StartsStale(PyInterpreterState *interp);
PyAPI_FUNC(const _PyCodeIR *) _PyCode_GetIR(PyCodeObject *co);

/* The IR of a code object that has one.  The words never change. */
static inline const _PyCodeIR *
_PyCode_IR(PyCodeObject *co)
{
    assert(co->_co_ir != NULL);
    return co->_co_ir;
}
#define _PyCode_IRWords(CO) (_PyCode_IR(CO)->words)
#define _PyCode_IRSize(CO) ((Py_ssize_t)_PyCode_IR(CO)->nwords)
#define _PyCode_FirstTraceable(CO) ((int)_PyCode_IR(CO)->first_traceable)
/* The slots below the temporaries: locals, cells, free variables, constant
 * homes and the discard slot.  co_nlocalsplus counts the first three. */
#define _PyCode_IRFixed(CO) ((int)_PyCode_IR(CO)->nfixed)

/* The offset in bytes into co_code of the stack instruction that word index
 * `word` of the IR stands for: what f_lasti, tb_lasti, the line table and the
 * monitoring events report.  Words of one instruction map to its offset, so
 * the result never decreases.  The end of the code, or a word before the
 * first, gives the length of co_code or -1. */
static inline int
_PyCode_WordOffset(PyCodeObject *co, int word)
{
    if (word < 0) {
        return -1;
    }
    const _PyCodeIR *ir = _PyCode_IR(co);
    if (word >= (int)ir->nwords) {
        return (int)(Py_SIZE(co) * sizeof(_Py_CODEUNIT));
    }
    return (int)(ir->pcmap[word] * sizeof(_Py_CODEUNIT));
}

/* The first word index of the instruction at byte offset `offset` of
 * co_code, or of the first instruction after it if it has no word of its own
 * (a load that folded into its consumer); the number of words past the end.
 * The inverse of _PyCode_WordOffset(). */
PyAPI_FUNC(int) _PyCode_OffsetWord(PyCodeObject *co, int offset);

/* Lower the stack bytecode of co: build its IR, or return NULL with an
 * exception set. */
extern _PyCodeIR *_PyIR_LowerCode(PyCodeObject *co);
extern _PyCodeIR *_PyIR_LowerCodeNoConst(PyCodeObject *co);
extern void _PyIR_Free(_PyCodeIR *ir);

/* Build-time pre-lowered static IR for frozen/startup stdlib modules. */
#define _PyFROZEN_IR_BLOOM_BITS  4096u
#define _PyFROZEN_IR_BLOOM_MASK  (_PyFROZEN_IR_BLOOM_BITS - 1u)
#define _PyFROZEN_IR_BLOOM_WORDS (_PyFROZEN_IR_BLOOM_BITS / 64u)

static inline uint64_t
_PyFrozenIR_MetaHash(uint32_t code_units, uint32_t exc_len, uint32_t line_len,
                     int32_t firstlineno, int32_t co_flags, int32_t nlocalsplus,
                     int32_t argcount, int32_t kwonlyargcount)
{
    uint64_t a = ((uint64_t)code_units << 32) | (uint64_t)exc_len;
    uint64_t b = ((uint64_t)line_len << 32) | (uint64_t)(uint32_t)firstlineno;
    uint64_t c = ((uint64_t)(uint32_t)co_flags << 32) | (uint64_t)(uint32_t)nlocalsplus;
    uint64_t d = ((uint64_t)(uint32_t)argcount << 32) | (uint64_t)(uint32_t)kwonlyargcount;
    uint64_t h = a ^ (b * UINT64_C(0x9e3779b185ebca87));
    h ^= c * UINT64_C(0xc2b2ae3d27d4eb4f);
    h ^= d * UINT64_C(0x165667b19e3779f9);
    h ^= h >> 30;
    h *= UINT64_C(0xbf58476d1ce4e5b9);
    h ^= h >> 27;
    return h;
}

extern uint64_t _PyFrozenIR_SchemaHash(void);
extern void _PyFrozenIR_CodeHash(PyCodeObject *co, uint64_t *h1_out,
                                 uint64_t *h2_out);
extern const _PyCodeIR *_PyFrozenIR_Lookup(PyInterpreterState *interp,
                                           PyCodeObject *co);
extern void _PyIR_BakeExecWords(const _PyIRWord *source, uint32_t nwords,
                                uint32_t nfixed, _PyIRWord *dst,
                                uint8_t *has_loop_out);
extern int _PyIR_FoldOneshotFeedback(_PyIRWord *words, uint32_t nwords,
                                     uint32_t *nfeedback_io, uint32_t *fbinit);
extern PyObject *_PyIR_AppendPycTrailer(PyCodeObject *root,
                                        PyObject *marshalled);
extern void _PyIR_AttachPycTrailer(PyCodeObject *root, const char *buf,
                                   size_t len);

/* Prove the admitted immutable image of co and build its plan. NULL means no
 * certified site; allocation failure returns -1 with an exception. The caller
 * owns the plan and releases it with _PyCode_FreeSemanticPlan(). The runtime
 * does not keep plans: only tests and the shadow comparison below read them. */
PyAPI_FUNC(int) _PyCode_BuildSemanticPlan(PyCodeObject *co, const _PyIRCodePlan **plan);
PyAPI_FUNC(void) _PyCode_FreeSemanticPlan(const _PyIRCodePlan *plan);

/* No allocation or callback. Query once before retirement cursor changes;
 * this development comparison never changes NULL authority. */
struct _PyInterpreterFrame;
PyAPI_FUNC(uint8_t) _PyIR_ShadowRetirement(struct _PyInterpreterFrame *frame,
                                        uint8_t reason,
                                        const _PyIRCodePlan *plan);

/* Scratch ranges are relative to nbindings. Bindings retain dynamic NULL
 * authority. Borrow ranges only while independently pinning code; a view does
 * not survive callbacks or transitions. */
typedef struct {
    uint16_t nbindings, scratch_limit;
    uint32_t nranges;
    const _PyIRPhaseRange *ranges;
} _PyIRHomeView;

/* A finite admitted protocol role, independent of whole-home map authority.
 * The caller holds a suspended-frame read claim or its actual successful
 * saved-state execution claim. Returns the receiver home or -1 without
 * allocating, preparing code or reading a home. */
PyAPI_FUNC(int) _PyIR_DelegatedReceiverHome(struct _PyInterpreterFrame *frame);

/* Free the executing copy of a code object that is being freed. */
extern void _PyCode_ClearExec(PyCodeObject *co);

/* The bytes that co's executing copy uses, for sys.getsizeof(). */
extern size_t _PyCode_ExecSizeOf(PyCodeObject *co);

/* The farthest exit of FOR_ITER and SEND that the assembler does not relax,
 * IR_MAX_FORWARD.  Tests lower it to relax every loop compiled after. */
PyAPI_DATA(int) _PyIR_MaxForward;

/* Decoding the words of a code object (its IR), by word index.  These
 * read the code object only, never its executing copy, whose handler ids
 * specialisation rewrites and whose slot-class flags the copy derives, but
 * whose fields are the same.  Monitoring rewrites no word of either. */

/* The generic handler of the instruction at index i: the head of its
 * family, the handler of a BINARY_OP operation, or an inline constant form,
 * as the assembler chose it.  The executing copy starts with it, and
 * deoptimisation restores it. */
static inline int
_PyCode_InstrHandler(PyCodeObject *co, int i)
{
    return IR_HANDLER(_PyCode_IRWords(co)[i]);
}

/* The number of words of the instruction at index i of co: 1, or a call
 * head's operand words too.  It is _PyIR_WordLength() of the code object's
 * word, which every walker over the words steps by. */
static inline int
_PyCode_InstrLength(PyCodeObject *co, int i)
{
    return _PyIR_WordLength(_PyCode_IRWords(co)[i]);
}

/* The oparg of word, whose format keeps it in a field or has none. */
PyAPI_FUNC(int) _PyIR_FieldOparg(_PyIRWord word);

/* The oparg of the instruction at index i of co as the stack instruction had
 * it, except that the oparg of a jump is the word index of its target, and
 * of FOR_ITER and SEND the distance in words from the next word to their
 * exit. */
PyAPI_FUNC(int) _PyCode_InstrOparg(PyCodeObject *co, int i);

/* The feedback index of the instruction at index i, or -1 if it has none. */
PyAPI_FUNC(int) _PyCode_InstrFbIndex(PyCodeObject *co, int i);

/* The word index that the instruction at index i jumps to, or -1 if it
 * does not jump.  END_ASYNC_FOR, which names its SEND, counts as a jump. */
PyAPI_FUNC(int) _PyCode_InstrTarget(PyCodeObject *co, int i);

/* The feedback entry of the instruction at instr in exec, a word of the
 * executing copy of co, or NULL. */
PyAPI_FUNC(_PyFbHeader *) _PyIR_InstrFeedback(PyCodeObject *co,
                                              const _PyCodeExec *exec,
                                              const _PyIRWord *instr);

/* Whether the word at index i of co is a jump that the assembler adds after
 * a relaxed FOR_ITER, SEND or conditional branch (_PyIR_H_TRAILING). */
PyAPI_FUNC(int) _PyCode_IsTrailing(PyCodeObject *co, int i);

/* Rewrite the handler of the word at instr of an executing copy, for
 * specialisation and instrumentation.  The fields never change, but other
 * threads may be dispatching on the word. */
static inline void
_PyIR_SetHandler(_PyIRWord *instr, int handler)
{
    assert(handler >= 0 && handler <= IR_HANDLER_MASK);
    _PyIRWord word = (*instr & ~(_PyIRWord)IR_HANDLER_MASK) | (_PyIRWord)handler;
#ifdef Py_GIL_DISABLED
    _Py_atomic_store_uint64_relaxed(instr, word);
#else
    *instr = word;
#endif
}

static inline const _PyIRFormat *
_PyIR_FormatOf(int handler)
{
    assert(handler >= 0 && handler < IR_NUM_HANDLERS);
    // An empty row is no handler: a number of another space (a stack opcode,
    // a CFG op) was taken for an id, as a guard build (PYJIT_IR_ID_BASE) finds
    assert(_PyIR_Formats[handler].flags & _PyIR_VALID);
    return &_PyIR_Formats[handler];
}

/* Static branch/jump target word index of words[i], or -1 if none/dynamic. */
static inline int
_PyIR_StaticTarget(const _PyIRWord *words, uint32_t i)
{
    _PyIRWord w = words[i];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(w));
    if (fmt->flags & _PyIR_NAMES_TARGET) {
        return -1;
    }
    if (fmt->flags & _PyIR_JUMPS) {
        return (int)IR_CD(w);
    }
    if (fmt->flags & _PyIR_FORWARD) {
        return (int)i + 1 + _PyIR_FormatDistance(fmt, w);
    }
    return -1;
}

/* Whether the flags of a canonical word, whose handler is valid, are ones
 * its handler admits: call-role flags on a call-family handler.  The
 * slot-class flags are the executing copy's. */
static inline int
_PyIR_CanonicalFlagsValid(_PyIRWord word)
{
    return (IR_FLAGS(word) & ~_PyIR_FormatOf(IR_HANDLER(word))->word_flags) == 0;
}

/* Whether the handler is a member of the CALL, CALL_KW or CALL_FUNCTION_EX
 * family: its words have operand words. */
static inline int
_PyIR_HandlerHasOperands(int handler)
{
    return _PyIR_CALL_SHAPED(_PyIR_FormatOf(handler)->operands);
}

/* The words of the call whose head is word: the head and its operand words.
 * The head's handler is not consulted, so it is right for any arm of the
 * call families, which keep every other field. */
static inline int
_PyIR_CallWordLength(_PyIRWord word)
{
    return 1 + (int)((IR_C(word) + IR_OPERANDS_PER_WORD - 1)
                     / IR_OPERANDS_PER_WORD);
}

/* The span operands of a register instruction (rop_check.pack): each has a
 * count field (role COUNT), and their elements, the spans in declaration
 * order, fill the head's trailing fields of role ELEMENT (nhead of them, at
 * most three), then operand words of four fields each after the fixed
 * operand words.  Both numbers are constants of the arm's layout, which the
 * generated handlers pass as literals.  Element j of the word whose head is
 * head: */
static inline Py_ALWAYS_INLINE int
_PyIR_SpanElementAt(const _PyIRWord *head, int nhead, int fixed, int j)
{
    if (j < nhead) {
        return (int)((head[0] >> (16 + 12 * (4 - nhead + j))) & IR_FIELD_MAX);
    }
    j -= nhead;
    return (int)((head[1 + fixed + j / IR_OPERANDS_PER_WORD]
                  >> (16 + 12 * (j % IR_OPERANDS_PER_WORD))) & IR_FIELD_MAX);
}

/* The number of head fields of a span format that hold elements */
static inline int
_PyIR_SpanHeadElements(const _PyIRFormat *fmt)
{
    int nhead = 0;
    for (int f = 0; f < 4; f++) {
        nhead += fmt->roles[f] == _PyIR_ROLE_ELEMENT;
    }
    return nhead;
}

/* Element j of a word whose handler is known only at run time, for the
 * decoders, the planner and the verifier; the handlers use the constant
 * geometry (_PyIR_SpanElementAt) */
static inline int
_PyIR_SpanElement(const _PyIRWord *head, int handler, int j)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    return _PyIR_SpanElementAt(head, _PyIR_SpanHeadElements(fmt),
                               fmt->fixed_words, j);
}

/* The spans of a span format: the number of COUNT fields, which are the
 * spans in declaration order, and the direction of each.  A Move has two,
 * its destinations and its sources.  A family with one span reads it when it
 * also has a destination of its own (Build's items) or no input of its own
 * (Raise's operands), and writes it otherwise (Unpack's destinations). */
static inline int
_PyIR_SpanCountFields(const _PyIRFormat *fmt)
{
    int n = 0;
    for (int f = 0; f < 4; f++) {
        n += fmt->roles[f] == _PyIR_ROLE_COUNT;
    }
    return n;
}

/* Whether the one span of a single-span format is read */
static inline int
_PyIR_SingleSpanReads(const _PyIRFormat *fmt)
{
    int has_dst = 0, has_input = 0;
    for (int f = 0; f < 4; f++) {
        has_dst |= fmt->roles[f] == _PyIR_ROLE_DST;
        has_input |= fmt->roles[f] >= _PyIR_ROLE_SRC;
    }
    return has_dst || !has_input;
}

/* A span format whose one span is destinations (Unpack's): it has no DST
 * role of its own and the span is not counted twice as Move's are */
static inline int
_PyIR_IsDstSpanFormat(const _PyIRFormat *fmt)
{
    if (fmt->operands != _PyIR_OPERANDS_SPANS || _PyIR_SpanCountFields(fmt) != 1) {
        return 0;
    }
    for (int f = 0; f < 4; f++) {
        if (fmt->roles[f] == _PyIR_ROLE_DST) {
            return 0;
        }
    }
    return 1;
}

/* Whether the format moves or retires homes: a Move's two spans, or a
 * Retire's one span of sources that may be vacant */
static inline int
_PyIR_IsMoveFormat(const _PyIRFormat *fmt)
{
    return fmt->operands == _PyIR_OPERANDS_SPANS &&
           (_PyIR_SpanCountFields(fmt) == 2 || (fmt->flags & _PyIR_VACANT_SPAN));
}

/* Typed bounds of a fixed-width GROUP home cluster: returns the group width
 * and writes its base home slot and whether it is a defined output group. */
static inline int
_PyIR_GroupBounds(const _PyIRWord *head, int handler,
                  _PyIRGroupHandle group, int *base_slot, int *is_output)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    assert(group.field >= 0 && group.field < 4);
    assert(fmt->roles[group.field] == _PyIR_ROLE_GROUP);
    if (base_slot != NULL) {
        *base_slot = (int)((head[0] >> (16 + 12 * group.field)) & IR_FIELD_MAX);
    }
    if (is_output != NULL) {
        *is_output = (fmt->flags & _PyIR_GROUP_OUT) != 0;
    }
    return (int)fmt->group;
}

/* Typed span-bounds query for COUNT-encoded operand spans: accepts ONLY a
 * _PyIRSpanHandle (rejecting _PyIRGroupHandle at compile time). Returns the
 * element count and sets *first and *is_source. */
static inline int
_PyIR_SpanBoundsForHandle(const _PyIRWord *head, int handler,
                          _PyIRSpanHandle span, int *first, int *is_source)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    int k = span.ordinal;
    int seen = 0, before = 0, count = 0;
    for (int f = 0; f < 4; f++) {
        if (fmt->roles[f] == _PyIR_ROLE_COUNT) {
            int c = (int)((head[0] >> (16 + 12 * f)) & IR_FIELD_MAX);
            if (seen++ < k) {
                before += c;
            }
            else if (seen == k + 1) {
                count = c;
            }
        }
    }
    *first = before;
    *is_source = seen == 2 ? k == 1 : _PyIR_SingleSpanReads(fmt);
    return count;
}

static inline int
_PyIR_WordLength(_PyIRWord word)
{
    int handler = IR_HANDLER(word);
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    if (fmt->operands == _PyIR_OPERANDS_SPANS) {
        // The head, the fixed operand words, and the elements past the
        // head's fields (rop_cgen.ArmLowerer.span_words)
        int total = 0;
        for (int f = 0; f < 4; f++) {
            if (fmt->roles[f] == _PyIR_ROLE_COUNT) {
                total += (int)((word >> (16 + 12 * f)) & IR_FIELD_MAX);
            }
        }
        return 1 + fmt->fixed_words
               + (total + 3 - _PyIR_SpanHeadElements(fmt)) / IR_OPERANDS_PER_WORD;
    }
    if (!_PyIR_HandlerHasOperands(handler)) {
        // A register instruction arm may have fixed operand words
        return 1 + _PyIR_FormatOf(handler)->fixed_words;
    }
    return _PyIR_CallWordLength(word);
}

/* Operand k of the call whose head is at head: the slot that it names, or for
 * the names of a CALL_KW the index in co_consts. */
static inline Py_ALWAYS_INLINE int
_PyIR_CallOperand(const _PyIRWord *head, int k)
{
    return (int)((head[1 + k / IR_OPERANDS_PER_WORD]
                  >> (16 + 12 * (k % IR_OPERANDS_PER_WORD))) & IR_FIELD_MAX);
}

/* The calls' operand layouts, from the base opcode of the head: whether the
 * first operand is the self slot, and how many trailing operands of the
 * head's C field are not slots (the names of a CALL_KW). */
static inline int
_PyIR_CallHasSelf(_PyIRWord word)
{
    return !(word & IR_F_NO_SELF) && !IR_IS_EX_WORD(word);
}

static inline int
_PyIR_CallSlotOperands(_PyIRWord word)
{
    return (int)IR_C(word) - IR_IS_KW_WORD(word);
}

/* Out-of-line lookup for CallKw kwnames constant index >= IR_FIELD_MAX. */
PyAPI_FUNC(uint32_t) _PyIR_LookupWideKwNames(const PyCodeObject *co,
                                             const _PyIRWord *head);

/* Return the co_consts index of a CallKw instruction's kwnames tuple.
 * Fast path reads the 12-bit trailing operand directly; sentinel IR_FIELD_MAX
 * falls back to _PyCodeIR.wide_kwnames for huge code objects (>= 4095 consts). */
static inline uint32_t
_PyIR_CallKwConstIndex(const PyCodeObject *co, const _PyIRWord *head)
{
    uint32_t idx = (uint32_t)_PyIR_CallOperand(head, (int)IR_C(head[0]) - 1);
    if (Py_UNLIKELY(idx == IR_FIELD_MAX)) {
        return _PyIR_LookupWideKwNames(co, head);
    }
    return idx;
}

/* Whether operand k of the call whose head is at head names a local (its
 * operand word's slot-class flag); a temporary is the call's to move */
static inline int
_PyIR_CallOperandIsLocal(const _PyIRWord *head, int k)
{
    return (head[1 + k / IR_OPERANDS_PER_WORD] & (IR_F_LOCAL_A << (k % IR_OPERANDS_PER_WORD))) != 0;
}

/* The slot-class flags of word in an executing copy of code with
 * nlocalsplus locals. */
static inline _PyIRWord
_PyIR_ExecLocalFlags(_PyIRWord word, uint32_t nlocalsplus)
{
    return (IR_A(word) < nlocalsplus ? IR_F_LOCAL_A : 0)
         | (IR_B(word) < nlocalsplus ? IR_F_LOCAL_B : 0)
         | (IR_C(word) < nlocalsplus ? IR_F_LOCAL_C : 0)
         | (IR_D(word) < nlocalsplus ? IR_F_LOCAL_D : 0);
}

/* The slot-class flags of C and D of the call whose head is at head in an
 * executing copy of code with nlocalsplus locals: what the call owes
 * (IR_F_CALL_OWES_CALLABLE and IR_F_CALL_OWES_OPERANDS).  The operand words
 * have their own fields, not yet carrying slot-class flags, and a CALL_KW's
 * names are not slots. */
static inline _PyIRWord
_PyIR_ExecCallFlags(const _PyIRWord *head, uint32_t nlocalsplus)
{
    uint32_t dst = IR_A(*head);
    uint32_t callable = IR_B(*head);
    _PyIRWord flags = callable >= nlocalsplus && callable != dst
                      ? IR_F_CALL_OWES_CALLABLE : 0;
    int slots = _PyIR_CallSlotOperands(*head);
    for (int k = 0; k < slots; k++) {
        uint32_t home = (uint32_t)_PyIR_CallOperand(head, k);
        if (home >= nlocalsplus && home != dst) {
            return flags | IR_F_CALL_OWES_OPERANDS;
        }
    }
    return flags;
}

/* The feedback block of the executing copy whose word 0 is WORDS, which
 * is the one with entries (the code's nfeedback is not 0) */
static inline _PyFbBlock *
_PyIR_FbBlock(const _PyIRWord *words)
{
    return (_PyFbBlock *)((const _PyCodeExec *)words - 1) - 1;
}

/* The feedback entry of field F, in the executing copy whose word 0 is
 * WORDS.  Entry 0 is the header that ends the vector before the block. */
static inline _PyFbHeader *
_PyIR_FbEntry(const _PyIRWord *words, uint32_t f)
{
    assert(f <= IR_FB_SHARED);
    /* Written from field 0, entry 0 less the shared field's units, so that
     * the address is word 0 and the field scaled plus a constant */
    char *field0 = (char *)_PyIR_FbBlock(words) - sizeof(_PyFbHeader)
                   - ((size_t)IR_FB_SHARED << IR_FB_UNIT_SHIFT);
    return (_PyFbHeader *)(field0 + ((size_t)f << IR_FB_UNIT_SHIFT));
}

/* The index in the feedback table fbinit of n words of the entry whose field
 * is FIELD, or -1.  The table is in order of field after entry 0, which has
 * no entry of its own to find. */
static inline int
_PyIR_FbFind(const uint32_t *fbinit, int n, uint32_t field)
{
    int low = 1, high = n - 1;
    while (low <= high) {
        int mid = (low + high) / 2;
        uint32_t u = _PyIR_FBINIT_FIELD(fbinit[mid]);
        if (u == field) {
            return mid;
        }
        if (u < field) {
            low = mid + 1;
        }
        else {
            high = mid - 1;
        }
    }
    return -1;
}

/* The index in co_fbinit of the entry that starts at unit, or -1 */
PyAPI_FUNC(int) _PyCode_FbOrdinal(PyCodeObject *co, uint32_t unit);

/* The number of units of co's feedback vector, 0 without entries */
PyAPI_FUNC(uint32_t) _PyCode_FbUnits(PyCodeObject *co);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_IR_H */

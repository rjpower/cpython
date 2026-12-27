/*
 * Final IR assembly (_PyIR_Assemble()): lowers compacted _PyRegCfg blocks from
 * Python/regcfg/compact.c into dense _PyCodeIR words, initial feedback,
 * semantic recovery rows, ingress recipes, and source-position tables.
 *
 * Sets each op's generic handler and word count (0 for deleted ops, >1 when
 * backward-loop relaxation adds helper words), allocates feedback ordinals in
 * priority order, relaxes long jumps, and aligns recovery/source rows.
 */

#include "Python.h"
#include "pycore_code.h"            // PyCodeObject
#include "pycore_flowgraph.h"
#include "pycore_jit.h"             // _PyJIT_OFF
#include "pycore_ir.h"              // _PyCodeIR, IR_WORD()
#include "pycore_ir_source.h"
#include "pycore_opcode_utils.h"    // IS_BACKWARDS_JUMP_OPCODE
#include "pycore_opcode_metadata.h" // _PyOpcode_num_popped
#include "pycore_regcfg.h"          // _PyRegCfg, _PyRegCfg_OpSlotsInline
#include "pycore_rop_metadata.h"    // ROP_OP_Call_Generic, ROP_FIRST_HANDLER
#include "pycore_symtable.h"        // _Py_SourceLocation
#include "pycore_tuple.h"           // PyTuple_GET_VALUE()
#include "pycore_value.h"           // Canonical constant representation

#include <stdbool.h>

#undef SUCCESS
#undef ERROR
#define SUCCESS 0
#define ERROR -1
#define RETURN_IF_ERROR(X)  \
    if ((X) < 0) {          \
        return ERROR;       \
    }

#define ALIGN8(N) (((N) + 7) & ~(size_t)7)

enum {
    ASM_WORDS_STACK = 128,
    ASM_FB_STACK = 64,
    ASM_EXC_STACK = 128,
};

/* A growing byte array of scratch memory, optionally backed by a stack buffer */
typedef struct {
    uint8_t *data;
    size_t size;
    size_t alloc;
    uint8_t *inline_buf;
} buffer;

struct assembler {
    int a_nwords;
    int a_nfb;                 /* feedback entries, entry 0 included */
    int a_first_traceable;     /* first traceable resume word, or -1 */
    uint32_t *a_fbinit;        /* the feedback table, a_nfb entries */
    _PyIRWord *a_words;
    _PyCodeIR *a_direct_ir;    /* pre-allocated _PyCodeIR when no exc/src */
    buffer a_exceptions;       /* the exception table, in word units */
    buffer a_records;          /* recovery events of the source-only spans */
    buffer a_positions;        /* the position of each */
    buffer a_recipes;          /* the ingress recipes, int32_t entries */
    buffer a_wide_kwnames;     /* wide CallKw kwnames (_PyIRWideKwNames) */
    _PyIRScope *a_scopes;      /* structured lexical scopes, or NULL */
    uint32_t a_nscopes;
    uint32_t *a_pcmap;
    _PyIRWord a_words_buf[ASM_WORDS_STACK];
    uint32_t a_fbinit_buf[ASM_FB_STACK];
    uint32_t a_pcmap_buf[ASM_WORDS_STACK];
    uint8_t a_exc_buf[ASM_EXC_STACK];
};

static inline void
assemble_init(struct assembler *a)
{
    a->a_nwords = 0;
    a->a_nfb = 0;
    a->a_first_traceable = -1;
    a->a_fbinit = NULL;
    a->a_words = NULL;
    a->a_direct_ir = NULL;
    a->a_pcmap = NULL;
    a->a_exceptions = (buffer){
        .data = a->a_exc_buf, .size = 0, .alloc = ASM_EXC_STACK,
        .inline_buf = a->a_exc_buf,
    };
    a->a_records = (buffer){0};
    a->a_positions = (buffer){0};
    a->a_recipes = (buffer){0};
    a->a_wide_kwnames = (buffer){0};
    a->a_scopes = NULL;
    a->a_nscopes = 0;
}

static int
buffer_reserve(buffer *b, size_t extra)
{
    if (b->size + extra <= b->alloc) {
        return SUCCESS;
    }
    size_t alloc = Py_MAX(b->alloc * 2, b->size + extra);
    uint8_t *data;
    if (b->inline_buf != NULL && b->data == b->inline_buf) {
        data = PyMem_Malloc(alloc);
        if (data != NULL && b->size > 0) {
            memcpy(data, b->data, b->size);
        }
    }
    else {
        data = PyMem_Realloc(b->data, alloc);
    }
    if (data == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    b->data = data;
    b->alloc = alloc;
    return SUCCESS;
}

static int
buffer_write(buffer *b, const void *bytes, size_t n)
{
    RETURN_IF_ERROR(buffer_reserve(b, n));
    memcpy(b->data + b->size, bytes, n);
    b->size += n;
    return SUCCESS;
}

static inline void
buffer_free(buffer *b)
{
    if (b->data != b->inline_buf) {
        PyMem_Free(b->data);
    }
}

static void
assemble_free(struct assembler *a)
{
    if (a->a_fbinit != NULL && a->a_fbinit != a->a_fbinit_buf) {
        PyMem_Free(a->a_fbinit);
    }
    if (a->a_direct_ir != NULL) {
        PyMem_Free(a->a_direct_ir);
    }
    else {
        if (a->a_words != NULL && a->a_words != a->a_words_buf) {
            PyMem_Free(a->a_words);
        }
        if (a->a_pcmap != NULL && a->a_pcmap != a->a_pcmap_buf) {
            PyMem_Free(a->a_pcmap);
        }
    }
    buffer_free(&a->a_exceptions);
    buffer_free(&a->a_records);
    buffer_free(&a->a_positions);
    buffer_free(&a->a_recipes);
    buffer_free(&a->a_wide_kwnames);
    PyMem_Free(a->a_scopes);
}


/* The caller has reserved room for the entry */
static inline void
write_except_byte(struct assembler *a, int byte) {
    a->a_exceptions.data[a->a_exceptions.size++] = byte;
}

#define CONTINUATION_BIT 64

static void
assemble_emit_exception_table_item(struct assembler *a, int value, int msb)
{
    assert ((msb | 128) == 128);
    assert(value >= 0 && value < (1 << 30));
    if (value >= 1 << 24) {
        write_except_byte(a, (value >> 24) | CONTINUATION_BIT | msb);
        msb = 0;
    }
    if (value >= 1 << 18) {
        write_except_byte(a, ((value >> 18)&0x3f) | CONTINUATION_BIT | msb);
        msb = 0;
    }
    if (value >= 1 << 12) {
        write_except_byte(a, ((value >> 12)&0x3f) | CONTINUATION_BIT | msb);
        msb = 0;
    }
    if (value >= 1 << 6) {
        write_except_byte(a, ((value >> 6)&0x3f) | CONTINUATION_BIT | msb);
        msb = 0;
    }
    write_except_byte(a, (value&0x3f) | msb);
}

/* See InternalDocs/exception_handling.md for details of layout */
#define MAX_SIZE_OF_ENTRY 25

/* The ingress recipe of op's exceptional edge, as an index + 1 in the
 * recipe table, or 0: the pairs of a source slot and a parameter's home that
 * compaction did not already make one.  Equal recipes share an entry. */
static int
assemble_recipe(struct assembler *a, _PyRegCfg *cfg, const _PyRegOp *op,
                int *index)
{
    *index = 0;
    const int *src = &cfg->operands[op->in + op->nread + op->nimplicit
                                    - op->nrecipe];
    if (op->nrecipe == 0) {
        return SUCCESS;
    }
    int pairs_buf[32];
    int32_t entry_buf[67];
    int *pairs = op->nrecipe <= 16
        ? pairs_buf : PyMem_Malloc(2 * (size_t)op->nrecipe * sizeof(int));
    int32_t *entry = op->nrecipe <= 16
        ? entry_buf : PyMem_Malloc((4 * (size_t)op->nrecipe + 3) * sizeof(int32_t));
    if (entry == NULL || pairs == NULL) {
        if (pairs != pairs_buf) {
            PyMem_Free(pairs);
        }
        if (entry != entry_buf) {
            PyMem_Free(entry);
        }
        PyErr_NoMemory();
        return ERROR;
    }
    const _PyRegOpCold *cold = _PyRegCfg_OpCold(cfg, op);
    int n = 0;
    for (int q = 0; q < op->nrecipe; q++) {
        int from, home;
        if (op->flags & _PyReg_SLOT_RECIPE) {
            // A word of resolution names slots
            from = cfg->operands[cold->recipe + 2 * q];
            home = cfg->operands[cold->recipe + 2 * q + 1];
        }
        else {
            from = _PyRegCfg_Slot(cfg, src[q]);
            home = _PyRegCfg_Slot(
                cfg, _PyReg_CANON(cfg, cfg->operands[cold->recipe + q]));
        }
        if (from != home) {
            pairs[n] = from;
            pairs[op->nrecipe + n] = home;
            n++;
        }
    }
    int res = SUCCESS;
    if (n == 0) {
        goto done;
    }
    int entries = _PyRegCfg_SequenceRecipe(n, pairs, pairs + op->nrecipe, entry);
    if (entries < 0) {
        res = ERROR;
        goto done;
    }
    size_t size = (size_t)entries * sizeof(int32_t);
    const int32_t *table = (const int32_t *)a->a_recipes.data;
    size_t count = a->a_recipes.size / sizeof(int32_t);
    for (size_t at = 0; at < count; at += _PyIR_RecipeSize(&table[at])) {
        if (_PyIR_RecipeSize(&table[at]) == entries &&
            memcmp(&table[at], entry, size) == 0)
        {
            *index = (int)at + 1;
            goto done;
        }
    }
    res = buffer_write(&a->a_recipes, entry, size);
    *index = res == SUCCESS ? (int)count + 1 : 0;
done:
    if (pairs != pairs_buf) {
        PyMem_Free(pairs);
    }
    if (entry != entry_buf) {
        PyMem_Free(entry);
    }
    return res;
}

static int
assemble_emit_exception_table_entry(struct assembler *a, int start, int end,
                                    _PyRegCfg *cfg, int h, int recipe)
{
    RETURN_IF_ERROR(buffer_reserve(&a->a_exceptions, MAX_SIZE_OF_ENTRY));
    int size = end-start;
    assert(end > start);
    _PyRegBlock *handler = &cfg->blocks[h];
    int target = handler->word;
    /* The handler starts with the exception on top of the stack, at depth
     * startdepth - 1, and lasti, if it keeps it, below: the entry names
     * the slot of the exception, whose temporary is canonical. */
    int exc_slot = cfg->nlocalsplus + handler->startdepth - 1;
    assert(exc_slot - handler->preserve_lasti >= cfg->nlocalsplus);
    int slot_lasti = (exc_slot<<1) | handler->preserve_lasti;
    assemble_emit_exception_table_item(a, start, (1<<7));
    assemble_emit_exception_table_item(a, size, 0);
    assemble_emit_exception_table_item(a, target, 0);
    assemble_emit_exception_table_item(a, slot_lasti, 0);
    assemble_emit_exception_table_item(a, recipe, 0);
    return SUCCESS;
}

/* Word 0 of every code: its Start word (py.Start, Python/register_ops/
 * resume.rop), which no op of the CFG stands for.  A pushed frame runs it
 * first; it goes on at the next word or, past the entry RESUME, at the one
 * after (its entry, a distance of 1 in field A).  Its location is the first
 * instruction's. */
#define START_WORDS 1

/* An entry per range of words with one handler and one recipe */
static int
assemble_exception_table(struct assembler *a, _PyRegCfg *cfg)
{
    int ioffset = START_WORDS;
    int handler = -1, recipe = 0;
    int start = -1;
    for (int i = 0; i < cfg->nops; i++) {
        _PyRegOp *op = &cfg->ops[i];
        int op_recipe = recipe;
        if (op->except >= 0 && op->nwords) {
            RETURN_IF_ERROR(assemble_recipe(a, cfg, op, &op_recipe));
        }
        if (op->except != handler || op_recipe != recipe) {
            if (handler >= 0 && ioffset > start) {
                RETURN_IF_ERROR(
                    assemble_emit_exception_table_entry(a, start, ioffset,
                                                        cfg, handler, recipe));
            }
            start = ioffset;
            handler = op->except;
            recipe = op_recipe;
        }
        ioffset += op->nwords;
    }
    if (handler >= 0 && ioffset > start) {
        RETURN_IF_ERROR(assemble_emit_exception_table_entry(a, start, ioffset,
                                                            cfg, handler,
                                                            recipe));
    }
    return SUCCESS;
}


/* Source-only operations occupy no word. Find the actual continuation first,
 * then record only this edge's eliminated source lines and exception state. */
static int
assemble_source_edge(struct assembler *a, _PyRegCfg *cfg, int from,
                     int edge, int block, int first)
{
    int b = block, i = first;
    while (b < cfg->nblocks) {
        if (i == cfg->blocks[b].end) {
            if (!cfg->blocks[b].falls_through || b + 1 == cfg->nblocks) {
                return SUCCESS;
            }
            i = cfg->blocks[++b].start;
            continue;
        }
        if (cfg->ops[i].nwords) {
            break;
        }
        i++;
    }
    if (b == cfg->nblocks) {
        return SUCCESS;
    }
    int to = cfg->ops[i].word;
    for (int j = first; j < i; j++) {
        _PyRegOp *op = &cfg->ops[j];
        if (!(op->flags & _PyReg_SOURCE_ORIGIN) ||
            !(op->opcode == NOP || (op->flags & _PyReg_ELIDED_NOP)))
        {
            continue;
        }
        _PyIRRecoveryEvent event = {
            .from = from, .to = to, .edge = edge,
            .handler = -1, .exc_slot = 0, .lasti = 0, .recipe = 0,
        };
        if (op->except >= 0) {
            _PyRegBlock *handler = &cfg->blocks[op->except];
            event.handler = handler->word;
            event.exc_slot = cfg->nlocalsplus + handler->startdepth - 1;
            event.lasti = handler->preserve_lasti;
            RETURN_IF_ERROR(assemble_recipe(a, cfg, op, &event.recipe));
        }
        unsigned char encoded[_PyIR_RECOVERY_RECORD];
        _PyIRSemantic_EncodeEvent(encoded, &event);
        RETURN_IF_ERROR(buffer_write(&a->a_records, encoded, sizeof(encoded)));
        const _PyRegOpCold *cold = &cfg->op_cold[j];
        _PyIRPosition position = {-1, -1, -1, -1, -1};
        if (cold->loc.lineno > 0) {
            position = (_PyIRPosition){cold->loc.lineno, cold->loc.end_lineno,
                                      cold->loc.col_offset, cold->loc.end_col_offset,
                                      cold->srcoff};
        }
        unsigned char location[_PyIR_POSITION_RECORD];
        _PyIRPositions_EncodeEvent(location, &position);
        RETURN_IF_ERROR(buffer_write(&a->a_positions, location, sizeof(location)));
    }
    return SUCCESS;
}

static int
assemble_source_map(struct assembler *a, _PyRegCfg *cfg)
{
    /* There is no executed predecessor before the real entry prologue.
     * Do not accept a leading source-only span without entry semantics. */
    for (int i = 0; i < cfg->nops && !cfg->ops[i].nwords; i++) {
        _PyRegOp *op = &cfg->ops[i];
        if ((op->flags & _PyReg_SOURCE_ORIGIN) &&
            (op->opcode == NOP || (op->flags & _PyReg_ELIDED_NOP)))
        {
            PyErr_SetString(PyExc_SystemError,
                            "source-only span before executable entry");
            return ERROR;
        }
    }
    for (int b = 0; b < cfg->nblocks; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        for (int i = blk->start; i < blk->end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (!op->nwords) {
                continue;
            }
            const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
            if (op->target >= 0 && !(fmt->flags & _PyIR_NAMES_TARGET)) {
                int target = op->target;
                int tstart = cfg->blocks[target].start;
                if (!(tstart < cfg->blocks[target].end &&
                      cfg->ops[tstart].nwords))
                {
                    RETURN_IF_ERROR(
                        assemble_source_edge(a, cfg, op->word, _PyIR_EDGE_TAKEN,
                                             target, tstart));
                }
            }
            if (!_PyRegOp_EndsFlow(op->opcode)) {
                if (!(i + 1 < blk->end && cfg->ops[i + 1].nwords)) {
                    RETURN_IF_ERROR(
                        assemble_source_edge(a, cfg, op->word,
                                             _PyIR_EDGE_FALLTHROUGH, b,
                                             i + 1));
                }
            }
        }
    }
    return SUCCESS;
}

/* Words: choosing handlers, feedback entries, layout and encoding */

/* The loop word of a for statement: the ForIter arm that the translator
 * emits, before any specialization chooses another */
#define IS_FOR_ITER(op) ((op)->opcode == ROP_OP_ForIter_Generic)

/* The delegation word of await and yield from */
#define IS_SEND(op) ((op)->opcode == ROP_OP_Send_Generic)
#define IS_CLEANUP_THROW(op) ((op)->opcode == ROP_OP_CleanupThrow_Generic)

/* The farthest exit of FOR_ITER and SEND that the assembler does not relax */
int _PyIR_MaxForward = IR_MAX_FORWARD;

/* Both outcomes name real continuations: fallthrough jumps over the exit
 * jump, and completion takes the exit jump. No cleanup word is a target. */
#define RELAXED_FOR_ITER_WORDS 3
#define RELAXED_SEND_WORDS 3
#define RELAXED_BRANCH_WORDS 3

/* A code object past a register IR field limit.  The code is valid stack
 * bytecode, so the first call raises, and _PyIR_LowerCode() names the code. */
static int
too_large(const char *what, int value)
{
    PyErr_Format(PyExc_RuntimeError,
                 "code object too large: %s %d exceeds the register IR limit",
                 what, value);
    return ERROR;
}

/* The operand words of a call head with n operands */
static int
operand_word_count(int n)
{
    return (n + IR_OPERANDS_PER_WORD - 1) / IR_OPERANDS_PER_WORD;
}

/* The operands of a call (calls80, section 1), after the callable, which
 * the head names.  CALL and CALL_KW take the self input unless it is
 * virtual NULL, then the arguments, then for CALL_KW the names, which are
 * an immediate; CALL_FUNCTION_EX takes the positional arguments and, unless
 * it is virtual NULL, the keyword arguments. */
static int
call_has_self(const _PyRegOp *op)
{
    return op->opcode != ROP_OP_CallEx_Generic &&
           !(op->flags & _PyReg_CALL_NO_SELF);
}

static int
call_noperands(const _PyRegOp *op)
{
    if (op->opcode == ROP_OP_CallEx_Generic) {
        return 1 + !(op->flags & _PyReg_CALL_NO_KWARGS);
    }
    return op->nread - 1 - !call_has_self(op);
}

/* The field of operand k of op: a slot, or for the names of a CALL_KW the
 * index of their tuple in co_consts (or IR_FIELD_MAX sentinel when >= 4095,
 * resolved via _PyCodeIR.wide_kwnames). */
static uint32_t
call_operand_field(_PyRegCfg *cfg, const _PyRegOp *op, int k, int n)
{
    if (op->opcode == ROP_OP_CallKw_Generic && k == n - 1) {
        int kwnames = _PyRegCfg_OpCold(cfg, op)->kwnames;
        if (kwnames <= 0) {
            return 0;
        }
        uint32_t idx = (uint32_t)(kwnames - 1);
        return idx < IR_FIELD_MAX ? idx : IR_FIELD_MAX;
    }
    const int *in = _PyReg_IN(cfg, op);
    int first = op->opcode == ROP_OP_CallEx_Generic ? 2 : 2 - call_has_self(op);
    return (uint32_t)_PyRegCfg_Slot(cfg, in[first + k]);
}

/* The words that follow the head of op: fields A to D of word k name
 * operands 4k to 4k + 3, and an unused field holds IR_FIELD_MAX. */
static void
encode_operand_words(_PyRegCfg *cfg, _PyRegOp *op, _PyIRWord *words)
{
    int n = op->noperands;
    for (int k = 0; k < operand_word_count(n); k++) {
        uint32_t fields[IR_OPERANDS_PER_WORD];
        for (int f = 0; f < IR_OPERANDS_PER_WORD; f++) {
            int i = k * IR_OPERANDS_PER_WORD + f;
            fields[f] = i < n ? call_operand_field(cfg, op, i, n)
                              : IR_FIELD_MAX;
        }
        words[k] = IR_WORD(IR_OPERANDS, fields[0], fields[1], fields[2], fields[3]);
    }
}

/* The spans of a span instruction (Python/register_ops/values.rop and
 * displays.rop): the counts of its spans in declaration order, and their
 * slots in that order.  A Move has two spans: its destinations are its
 * outputs and its sources its inputs (resolution's moves hold slots,
 * _PyReg_MOVE_SLOTS).  A family with one span has a fixed destination
 * (Build: the span is its inputs) or fixed sources (its span is its
 * outputs). */
static int
span_elems(_PyRegCfg *cfg, const _PyRegOp *op, int counts[2], int *elems)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(op->handler);
    if (op->flags & _PyReg_MOVE_SLOTS) {
        const int *e = &cfg->operands[op->in];
        counts[0] = e[0];
        counts[1] = e[1];
        for (int k = 0; k < e[0] + e[1]; k++) {
            elems[k] = e[2 + k];
        }
        return e[0] + e[1];
    }
    int span_out = 0, nfixed_in = 0;
    for (int f = 0; f < 4; f++) {
        nfixed_in += fmt->roles[f] >= _PyIR_ROLE_SRC;
    }
    if (_PyIR_SpanCountFields(fmt) == 2) {
        counts[0] = op->nout;
        counts[1] = op->nread;
        span_out = 1;
    }
    else {
        // The span is the outputs unless the word reads it (_PyIR_SingleSpanReads())
        span_out = !_PyIR_SingleSpanReads(fmt);
        counts[0] = span_out ? op->nout : op->nread - nfixed_in;
    }
    int n = 0;
    if (_PyIR_SpanCountFields(fmt) == 2) {
        for (int j = 0; j < op->nout; j++) {
            elems[n++] = _PyRegCfg_Slot(cfg, _PyReg_OUT(cfg, op)[j]);
        }
        for (int k = 0; k < op->nread; k++) {
            elems[n++] = _PyRegCfg_Slot(cfg, _PyReg_IN(cfg, op)[k]);
        }
    }
    else if (span_out) {
        // Unpack's destinations, which the translator keeps in stack order
        // (the first target on top, the last output): the word names them
        // in target order, the order its rows give the items in
        for (int j = op->nout - 1; j >= 0; j--) {
            elems[n++] = _PyRegCfg_Slot(cfg, _PyReg_OUT(cfg, op)[j]);
        }
    }
    else {
        for (int k = nfixed_in; k < op->nread; k++) {
            elems[n++] = _PyRegCfg_Slot(cfg, _PyReg_IN(cfg, op)[k]);
        }
    }
    return n;
}

static int
span_nelems(_PyRegCfg *cfg, const _PyRegOp *op)
{
    if (op->flags & _PyReg_MOVE_SLOTS) {
        return cfg->operands[op->in] + cfg->operands[op->in + 1];
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(op->handler);
    if (_PyIR_SpanCountFields(fmt) == 2) {
        return op->nout + op->nread;
    }
    int nfixed_in = 0;
    for (int f = 0; f < 4; f++) {
        nfixed_in += fmt->roles[f] >= _PyIR_ROLE_SRC;
    }
    return _PyIR_SingleSpanReads(fmt) ? op->nread - nfixed_in : op->nout;
}

/* The words of a span instruction (pycore_ir.h, _PyIR_SpanElement()): the
 * counts in the head's COUNT fields, the first elements in its ELEMENT
 * fields, the rest in operand words of four fields each. */
static int
span_word_count(const _PyIRFormat *fmt, int nelems)
{
    int nhead = 0;
    for (int f = 0; f < 4; f++) {
        nhead += fmt->roles[f] == _PyIR_ROLE_ELEMENT;
    }
    return 1 + fmt->fixed_words
           + operand_word_count(nelems > nhead ? nelems - nhead : 0);
}

static int
encode_spans(_PyRegCfg *cfg, _PyRegOp *op, const _PyIRFormat *fmt,
             _PyIRWord *words)
{
    int n = span_nelems(cfg, op);
    int counts[2] = {0, 0};
    int elems_buf[32];
    int *elems = n <= 32 ? elems_buf
                         : PyMem_Malloc(Py_MAX(n, 1) * sizeof(int));
    if (elems == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    span_elems(cfg, op, counts, elems);
    _PyRegSlots slots;
    _PyRegCfg_OpSlotsInline(cfg, op, &slots);
    uint32_t fields[4];
    int c = 0, e = 0, fixed_in = 0, ndst = 0;
    for (int f = 0; f < 4; f++) {
        int role = fmt->roles[f];
        if (role == _PyIR_ROLE_COUNT) {
            if (counts[c] < 0 || counts[c] > IR_FIELD_MAX) {
                if (elems != elems_buf) {
                    PyMem_Free(elems);
                }
                return too_large("span count", counts[c]);
            }
            fields[f] = (uint32_t)counts[c++];
        }
        else if (role == _PyIR_ROLE_ELEMENT) {
            fields[f] = e < n ? (uint32_t)elems[e++] : IR_FIELD_MAX;
        }
        else if (role == _PyIR_ROLE_DST) {
            fields[f] = (uint32_t)slots.out[ndst++];
        }
        else if (role >= _PyIR_ROLE_SRC) {
            fields[f] = (uint32_t)_PyRegCfg_Slot(cfg, _PyReg_IN(cfg, op)[fixed_in++]);
        }
        else if (role == _PyIR_ROLE_FB) {
            fields[f] = (uint32_t)(op->fb > 0 ? op->fb : IR_FB_SHARED);
        }
        else if (role == _PyIR_ROLE_IMM) {
            // A scalar next to the spans (Function's `present`, UnpackStar's
            // `shape`, PatternClass's `nargs`): the op's oparg
            if ((fmt->imm == _PyIR_LOC_CD && f == 2) ||
                (fmt->imm == _PyIR_LOC_BC && f == 1) ||
                (fmt->imm == _PyIR_LOC_AB && f == 0))
            {
                if (op->oparg < 0 || op->oparg > IR_CD_MAX) {
                    if (elems != elems_buf) {
                        PyMem_Free(elems);
                    }
                    return too_large("oparg", op->oparg);
                }
                fields[f] = (uint32_t)op->oparg & IR_FIELD_MAX;
                fields[f + 1] = (uint32_t)op->oparg >> 12;
                f++;
            }
            else {
                if (op->oparg < 0 || op->oparg > IR_FIELD_MAX) {
                    if (elems != elems_buf) {
                        PyMem_Free(elems);
                    }
                    return too_large("oparg", op->oparg);
                }
                fields[f] = (uint32_t)op->oparg;
            }
        }
        else {
            fields[f] = 0;
        }
    }
    words[0] = IR_WORD(op->handler, fields[0], fields[1], fields[2], fields[3]);
    for (int w = 0; e < n; w++) {
        for (int f = 0; f < IR_OPERANDS_PER_WORD; f++) {
            fields[f] = e < n ? (uint32_t)elems[e++] : IR_FIELD_MAX;
        }
        words[1 + fmt->fixed_words + w] = IR_WORD(IR_OPERANDS, fields[0],
                                                  fields[1], fields[2], fields[3]);
    }
    if (elems != elems_buf) {
        PyMem_Free(elems);
    }
    return SUCCESS;
}

/* The call-role flags of op's word, which the CallRoles pass proved
 * (Python/regcfg/passes.c): IR_F_NO_SELF for CALL and CALL_KW,
 * IR_F_NO_KW for CALL_FUNCTION_EX. */
static int
call_role_flags(const _PyRegOp *op)
{
    if (op->opcode == ROP_OP_CallEx_Generic) {
        return IR_F_EX | ((op->flags & _PyReg_CALL_NO_KWARGS) ? IR_F_NO_KW : 0);
    }
    if (op->opcode == ROP_OP_CallKw_Generic) {
        return IR_F_KW | ((op->flags & _PyReg_CALL_NO_SELF) ? IR_F_NO_SELF : 0);
    }
    if (op->opcode == ROP_OP_Call_Generic) {
        int flags = (op->flags & _PyReg_CALL_NO_SELF) ? IR_F_NO_SELF : 0;
        if (op->flags & _PyReg_CALL_UNINTERRUPTED) {
            flags |= IR_F_UNINTERRUPTED;
        }
        return flags;
    }
    assert(!(op->flags & (_PyReg_CALL_NO_SELF | _PyReg_CALL_NO_KWARGS |
                          _PyReg_CALL_UNINTERRUPTED)));
    return 0;
}

/* The generic handler of op: its opcode, or for BINARY_OP the handler of
 * its operation. */
static int
choose_handler(_PyRegOp *op, PyObject *consts)
{
    int opcode = op->opcode;
    /* A rule that emitted a register family's arm named its handler */
    assert(ROP_CFG_IS_ARM(opcode));
    return ROP_CFG_HANDLER(opcode);
}

/* END_ASYNC_FOR names its semantic SEND site for branch observation. */
static int
jump_target(_PyRegCfg *cfg, _PyRegOp *op)
{
    assert(op->target >= 0);
    _PyRegBlock *b = &cfg->blocks[op->target];
    if (op->opcode == ROP_OP_EndAsyncFor_Generic) {
        _PyRegOp *send = &cfg->ops[b->start];
        assert(IS_SEND(send));
        return send->word;
    }
    return b->word;
}

/* The oparg that the handlers of op read: the word index of the target of
 * a jump, the distance from the next word to the exit of FOR_ITER and
 * SEND, otherwise the oparg of the stack instruction. */
static inline int
handler_oparg(_PyRegCfg *cfg, _PyRegOp *op, const _PyIRFormat *fmt)
{
    if (fmt->flags & _PyIR_JUMPS) {
        return jump_target(cfg, op);
    }
    if ((fmt->flags & _PyIR_FORWARD) && fmt->target != _PyIR_LOC_NONE) {
        // A register instruction: the oparg is its immediate; the target
        // is written by encode()
        return op->oparg;
    }
    if (fmt->flags & _PyIR_FORWARD) {
        if (op->nwords > 1) {
            return 1;
        }
        return jump_target(cfg, op) - (op->word + 1);
    }
    if (_PyIR_CALL_SHAPED(fmt->operands)) {
        return call_noperands(op);
    }
    return op->oparg;
}

/* The order in which sites get feedback entries (pyjit/design/register-ir.md
 * G5): in a function-like body, sites inside a loop, then the rest. */
enum {
    FB_CLASS_LOOP,
    FB_CLASS_OTHER,
    FB_NCLASSES,
};

/* The sites inside a loop: the ops of the blocks of the natural loop of each
 * backward jump, which are its target and the blocks that reach the jump
 * without passing the target.  The flow graph has the edges of jumps and
 * fall-through, not of exceptions, so a handler laid out after the function
 * that jumps back into a loop does not put the code between them in it. */
static int
mark_loop_blocks(_PyRegCfg *cfg, char *blk_in_loop)
{
    enum {
        LOOP_BLK_STACK = 128,
        LOOP_PRED_STACK = 256,
    };
    int start_buf[LOOP_BLK_STACK + 2];
    int fill_buf[LOOP_BLK_STACK + 1];
    int seen_buf[LOOP_BLK_STACK + 1];
    int stack_buf[LOOP_BLK_STACK + 1];
    int pred_buf[LOOP_PRED_STACK];

    int n = cfg->nblocks;
    int blk_heap = (n > LOOP_BLK_STACK);
    int *start = blk_heap ? PyMem_Calloc(n + 2, sizeof(int)) : start_buf;
    int *fill = blk_heap ? PyMem_Malloc((size_t)(n + 1) * sizeof(int)) : fill_buf;
    int *seen = blk_heap ? PyMem_Calloc(n + 1, sizeof(int)) : seen_buf;
    int *stack = blk_heap ? PyMem_Malloc((size_t)(n + 1) * sizeof(int)) : stack_buf;
    int *pred = NULL;
    int pred_heap = 0;
    int res = ERROR;
    if (start == NULL || fill == NULL || seen == NULL || stack == NULL) {
        PyErr_NoMemory();
        goto done;
    }
    if (!blk_heap) {
        memset(start, 0, (size_t)(n + 2) * sizeof(int));
        memset(seen, 0, (size_t)(n + 1) * sizeof(int));
    }
    for (int pass = 0; pass < 2; pass++) {
        for (int b = 0; b < n; b++) {
            const _PyRegBlock *blk = &cfg->blocks[b];
            for (int i = blk->start; i <= blk->end; i++) {
                int succ = -1;
                if (i < blk->end) {
                    succ = cfg->ops[i].target;
                }
                else if (blk->falls_through && b + 1 < n) {
                    succ = b + 1;
                }
                if (succ < 0) {
                    continue;
                }
                if (pass == 0) {
                    start[succ + 1]++;
                }
                else {
                    pred[fill[succ]++] = b;
                }
            }
        }
        if (pass == 0) {
            for (int b = 0; b < n; b++) {
                start[b + 1] += start[b];
            }
            if (start[n] + 1 <= LOOP_PRED_STACK) {
                pred = pred_buf;
            }
            else {
                pred_heap = 1;
                pred = PyMem_Malloc((size_t)(start[n] + 1) * sizeof(int));
                if (pred == NULL) {
                    PyErr_NoMemory();
                    goto done;
                }
            }
            memcpy(fill, start, (size_t)n * sizeof(int));
        }
    }
    int stamp = 0;
    for (int b = 0; b < n; b++) {
        for (int i = cfg->blocks[b].start; i < cfg->blocks[b].end; i++) {
            int t = cfg->ops[i].target;
            if (t < 0 || t > b) {
                continue;
            }
            stamp++;
            int top = 0;
            seen[t] = stamp;
            blk_in_loop[t] = 1;
            if (seen[b] != stamp) {
                seen[b] = stamp;
                stack[top++] = b;
            }
            while (top > 0) {
                int x = stack[--top];
                blk_in_loop[x] = 1;
                for (int k = start[x]; k < start[x + 1]; k++) {
                    if (seen[pred[k]] != stamp) {
                        seen[pred[k]] = stamp;
                        stack[top++] = pred[k];
                    }
                }
            }
        }
    }
    res = SUCCESS;
done:
    if (blk_heap) {
        PyMem_Free(fill);
        PyMem_Free(start);
        PyMem_Free(seen);
        PyMem_Free(stack);
    }
    if (pred_heap) {
        PyMem_Free(pred);
    }
    return res;
}

/* The translator's Resume words (the rule of RESUME in Python/regcfg/rules.c) */
static inline int
is_resume_word(int opcode)
{
    return opcode == ROP_OP_Resume_Poll || opcode == ROP_OP_Resume_Warm;
}

static int
next_frontend_op(_PyRegCfg *cfg, int first, int skip_resume)
{
    while (first < cfg->nops) {
        int opcode = cfg->ops[first].opcode;
        if (opcode != _PyReg_DEAD && opcode != NOP &&
            !(skip_resume && is_resume_word(opcode)))
        {
            return first;
        }
        first++;
    }
    return -1;
}

static int
completion_error(_PyRegCfg *cfg, _PyRegOp *op, const char *detail)
{
    _PyRegSlots slots;
    _PyRegCfg_OpSlots(cfg, op, &slots);
    const _PyRegOpCold *cold = _PyRegCfg_OpCold(cfg, op);
    int handler_base = op->except < 0 ? cfg->nlocalsplus
        : cfg->nlocalsplus + cfg->blocks[op->except].startdepth - 1
          - cfg->blocks[op->except].preserve_lasti;
    int target = cold->completion ? cold->completion - 1
        : op->target >= 0 ? next_frontend_op(cfg, cfg->blocks[op->target].start, 0)
        : next_frontend_op(cfg, (int)(op - cfg->ops) + 1, 0);
    _PyRegOp *end = target >= 0 ? &cfg->ops[target] : NULL;
    const int *out = _PyReg_OUT(cfg, op);
    const int *in = end ? _PyReg_IN(cfg, end) : NULL;
    PyErr_Format(PyExc_SystemError,
        "invalid completion at line %d: %s "
        "(op=%d depth=%d nread=%d nout=%d base=%d dst=%d locals=%d "
        "handler=%d floor=%d target=%d target_op=%d target_nread=%d "
        "out=[%d,%d,%d] target_in=[%d,%d,%d])",
        cold->loc.lineno, detail, op->opcode, op->depth, op->nread, op->nout,
        slots.base, slots.out[0], cfg->nlocalsplus, op->except, handler_base,
        target, end ? end->opcode : -1, end ? end->nread : -1,
        op->nout > 0 ? out[0] : -1, op->nout > 1 ? out[1] : -1,
        op->nout > 2 ? out[2] : -1,
        end && end->nread > 0 ? in[0] : -1,
        end && end->nread > 1 ? in[1] : -1,
        end && end->nread > 2 ? in[2] : -1);
    return ERROR;
}

/* Allocation still sees the frontend's explicit ownership effects. Once its
 * physical homes are known, transfer each effect to its semantic producer.
 * Keep the frontend operations for allocation/verification; they get no word.
 * A shared END_SEND also has CLEANUP_THROW ingress, not just SEND ingress. */
static int
lower_completions(_PyRegCfg *cfg)
{
    int any_completion = 0;
    for (int i = 0; i < cfg->nops; i++) {
        _PyRegOp *op = &cfg->ops[i];
        if (IS_FOR_ITER(op) || IS_SEND(op)) {
            any_completion = 1;
            int target = next_frontend_op(cfg, cfg->blocks[op->target].start, 0);
            int expected = IS_FOR_ITER(op) ? END_FOR : END_SEND;
            if (target < 0 || cfg->ops[target].opcode != expected || op->nout != 3) {
                return completion_error(cfg, op, "missing completion producer/target");
            }
            _PyRegOp *end = &cfg->ops[target];
            if (end->nread != 3 ||
                memcmp(_PyReg_OUT(cfg, op), _PyReg_IN(cfg, end), 3 * sizeof(int)))
            {
                return completion_error(cfg, op, "completion window differs from producer");
            }
            end->flags |= _PyReg_COMPLETED;
            cfg->op_cold[i].completion = target + 1;
            if (IS_FOR_ITER(op)) {
                int pop = next_frontend_op(cfg, target + 1, 0);
                if (pop < 0 || cfg->ops[pop].opcode != ROP_OP_IterClose_Retire ||
                    cfg->ops[pop].nread != 2 ||
                    memcmp(_PyReg_IN(cfg, &cfg->ops[pop]),
                           _PyReg_OUT(cfg, op), 2 * sizeof(int)))
                {
                    return completion_error(cfg, op, "missing iterator retirement");
                }
                cfg->ops[pop].flags |= _PyReg_COMPLETED;
            }
        }
        else if (IS_CLEANUP_THROW(op)) {
            any_completion = 1;
            int target = op->target < 0 ? -1
                : next_frontend_op(cfg, cfg->blocks[op->target].start, 0);
            if (target < 0 || cfg->ops[target].opcode != END_SEND ||
                op->nout != 3 || cfg->ops[target].nread != 3 ||
                memcmp(_PyReg_OUT(cfg, op), _PyReg_IN(cfg, &cfg->ops[target]),
                       3 * sizeof(int)))
            {
                return completion_error(cfg, op, "throw completion window differs");
            }
            cfg->op_cold[i].completion = target + 1;
            cfg->ops[target].flags |= _PyReg_COMPLETED;
        }
        else if (op->opcode == RETURN_GENERATOR)
        {
            if (op->flags & _PyReg_DISCARD) {
                /* The initial resume input is always immortal None, so routing
                 * it to the discard slot cannot delay finalization or create a
                 * reference cycle.  Ordinary yields keep their Retire.Close so
                 * values sent into a bare yield are released immediately. */
                continue;
            }
            // The retirement of the initial resume input alone (rule_pop_top)
            int pop = next_frontend_op(cfg, i + 1, 1);
            if (pop >= 0 && cfg->ops[pop].opcode == ROP_OP_Retire_Close &&
                op->nout == 1 && cfg->ops[pop].nout == 0 &&
                cfg->ops[pop].nread == 1 &&
                _PyReg_IN(cfg, &cfg->ops[pop])[0] == _PyReg_OUT(cfg, op)[0])
            {
                op->flags |= _PyReg_DISCARD;
                cfg->ops[pop].flags |= _PyReg_COMPLETED | _PyReg_ELIDED_NOP;
            }
            else {
                return completion_error(cfg, op, "initial resume input is consumed");
            }
        }
    }
    if (!any_completion) {
        return SUCCESS;
    }
    /* Every entry into a removed completion block must have completed the
     * same operation already. Other iterator pops (e.g. any/all early exit)
     * remain explicit until their consuming branch contract is lowered. */
    for (int b = 0; b < cfg->nblocks; b++) {
        int first = next_frontend_op(cfg, cfg->blocks[b].start, 0);
        if (first < 0 || first >= cfg->blocks[b].end ||
            !(cfg->ops[first].flags & _PyReg_COMPLETED) ||
            (cfg->ops[first].opcode != END_FOR && cfg->ops[first].opcode != END_SEND))
        {
            continue;
        }
        for (int p = 0; p < cfg->nblocks; p++) {
            _PyRegBlock *pred = &cfg->blocks[p];
            for (int j = pred->start; j < pred->end; j++) {
                _PyRegOp *incoming = &cfg->ops[j];
                if (incoming->target == b && incoming->opcode != ROP_OP_EndAsyncFor_Generic &&
                    cfg->op_cold[j].completion != first + 1)
                {
                    return completion_error(cfg, incoming, "uncompleted edge into completion");
                }
            }
            if (p + 1 == b && pred->falls_through) {
                int last = pred->end - 1;
                while (last >= pred->start &&
                       (cfg->ops[last].opcode == NOP || cfg->ops[last].opcode == _PyReg_DEAD))
                {
                    last--;
                }
                if (last < pred->start || cfg->op_cold[last].completion != first + 1) {
                    return completion_error(cfg, &cfg->ops[first], "uncompleted fallthrough");
                }
            }
        }
    }
    for (int i = 0; i < cfg->nops; i++) {
        _PyRegOp *op = &cfg->ops[i];
        int comp = cfg->op_cold[i].completion;
        if (!comp) {
            continue;
        }
        _PyRegSlots slots;
        _PyRegCfg_OpSlots(cfg, op, &slots);
        int count = IS_FOR_ITER(op) ? 2 : IS_SEND(op) ? 3 : 4;
        int limit = cfg->nlocalsplus + cfg->ntemps;
        if (slots.base < cfg->nlocalsplus || slots.base > limit - count) {
            return completion_error(cfg, op, "physical completion window is outside frame");
        }
        int handler_base = cfg->nlocalsplus;
        if (op->except >= 0) {
            _PyRegBlock *handler = &cfg->blocks[op->except];
            handler_base += handler->startdepth - 1 - handler->preserve_lasti;
        }
        /* Final code construction proves the actual handler cannot read a
         * retired home before redefining it. A preserved exception prefix may
         * contain dead implicit unwind anchors, as in generator wrappers. */
        int dst = slots.out[0];
        if (!IS_FOR_ITER(op)) {
            _PyRegSlots completed;
            _PyRegCfg_OpSlots(cfg, &cfg->ops[comp - 1], &completed);
            dst = completed.out[0];
        }
        if (dst != IR_NO_DST &&
            (dst < 0 || dst >= limit ||
             (dst >= cfg->nlocalsplus && dst < handler_base &&
              (dst < slots.base || dst >= slots.base + count)) ||
             (IS_FOR_ITER(op) && dst >= slots.base && dst < slots.base + 2)))
        {
            return completion_error(cfg, op, "completion destination aliases a live owner");
        }
    }
    return SUCCESS;
}

typedef struct {
    int op_idx;
    int blk_idx;
} fb_site;

static int
fb_sites_push(fb_site **sites, fb_site *stack_buf, int *nsites, int *cap,
              int op_idx, int blk_idx)
{
    if (*nsites >= *cap) {
        int ncap = (*cap) * 2;
        fb_site *buf;
        if (*sites == stack_buf) {
            buf = PyMem_Malloc((size_t)ncap * sizeof(fb_site));
            if (buf != NULL) {
                memcpy(buf, stack_buf, (size_t)(*nsites) * sizeof(fb_site));
            }
        }
        else {
            buf = PyMem_Realloc(*sites, (size_t)ncap * sizeof(fb_site));
        }
        if (buf == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
        *sites = buf;
        *cap = ncap;
    }
    (*sites)[(*nsites)++] = (fb_site){ .op_idx = op_idx, .blk_idx = blk_idx };
    return SUCCESS;
}

/* Fused pass: choose handlers, compute initial block/op word offsets, detect
 * back edges, and collect feedback-bearing sites in one pass over cfg->ops. */
static int
prepare_words(struct assembler *a, _PyRegCfg *cfg, PyObject *consts,
              int code_flags, fb_site **fb_sites, fb_site *fb_sites_buf,
              int *n_fb_sites, int *fb_sites_cap, int *has_back_edge,
              int *has_source_only, int *has_delegated, int *has_except,
              int *has_wide_kwnames)
{
    RETURN_IF_ERROR(lower_completions(cfg));
    int src_only = 0;
    int delegated = 0;
    int any_exc = 0;
    int wide_kw = 0;
    int back_edge = 0;
    int check_loops = (code_flags & CO_OPTIMIZED) != 0;
    int word = START_WORDS;
    _PyRegOp *const ops = cfg->ops;
    const _PyRegOpCold *const op_cold = cfg->op_cold;
    for (int b = 0; b < cfg->nblocks; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        blk->word = word;
        for (int i = blk->start; i < blk->end; i++) {
            _PyRegOp *op = &ops[i];
            op->fb = -1;
            op->word = word;
            if (check_loops && !back_edge && op->target >= 0 && op->target <= b) {
                back_edge = 1;
            }
            if (op->except >= 0) {
                any_exc = 1;
            }
            if (op->opcode == _PyReg_DEAD) {
                op->nwords = 0;
                continue;
            }
            // A register instruction arm is its own handler
            assert(ROP_CFG_IS_ARM(op->opcode) ||
                   (!IS_PSEUDO_INSTR(op->opcode) && IS_VALID_OPCODE(op->opcode)));
            // The marker of a generator's code runs nothing: a call creates the
            // generator, with its frame at the entry RESUME
            if (op->opcode == NOP || op->opcode == RETURN_GENERATOR ||
                (op->flags & (_PyReg_ELIDED | _PyReg_COMPLETED)))
            {
                // No word, so no handler
                op->handler = _PyIR_NO_HANDLER;
                op->nwords = 0;
                if ((op->flags & _PyReg_SOURCE_ORIGIN) &&
                    (op->opcode == NOP || (op->flags & _PyReg_ELIDED_NOP)))
                {
                    src_only = 1;
                }
                continue;
            }
            int h = choose_handler(op, consts);
            if (h < 0) {
                return ERROR;
            }
            op->handler = (uint16_t)h;
            if (h == ROP_HANDLER_YieldFrom_Delegated) {
                delegated = 1;
            }
            const _PyIRFormat *fmt = _PyIR_FormatOf(h);
            int nw = 1 + fmt->fixed_words;
            if (_PyIR_CALL_SHAPED(fmt->operands)) {
                int nops = call_noperands(op);
                if (nops > IR_FIELD_MAX) {
                    return too_large("call operands", nops);
                }
                if (op->opcode == ROP_OP_CallKw_Generic &&
                    op_cold[i].kwnames - 1 >= IR_FIELD_MAX)
                {
                    wide_kw = 1;
                }
                op->noperands = (int16_t)nops;
                nw += operand_word_count(nops);
            }
            else if (fmt->operands == _PyIR_OPERANDS_SPANS) {
                int n = span_nelems(cfg, op);
                int max_n = _PyIR_SpanCountFields(fmt) * IR_FIELD_MAX;
                if (n < 0 || n > max_n) {
                    return too_large("parallel move", n);
                }
                nw = span_word_count(fmt, n);
            }
            if (nw < 0 || nw > INT16_MAX) {
                return too_large("instruction words", nw);
            }
            op->nwords = (int16_t)nw;
            word += nw;
            // An arm may keep its entry in an operand word
            if (fmt->fb != _PyIR_LOC_NONE || fmt->fixed_words != 0) {
                assert(fmt->fb_size != 0 && fmt->fb_kind != FB_COUNTER);
                RETURN_IF_ERROR(fb_sites_push(fb_sites, fb_sites_buf,
                                              n_fb_sites, fb_sites_cap, i, b));
            }
        }
    }
    a->a_nwords = word;
    *has_back_edge = back_edge;
    *has_source_only = src_only;
    *has_delegated = delegated;
    *has_except = any_exc;
    *has_wide_kwnames = wide_kw;
    return SUCCESS;
}

static int
fbinit_ensure(struct assembler *a, int *fb_cap, int needed)
{
    if (needed <= *fb_cap) {
        return SUCCESS;
    }
    int ncap = Py_MAX(*fb_cap * 2, needed);
    uint32_t *buf;
    if (a->a_fbinit == a->a_fbinit_buf) {
        buf = PyMem_Malloc((size_t)ncap * sizeof(uint32_t));
        if (buf != NULL) {
            memcpy(buf, a->a_fbinit_buf, (size_t)(*fb_cap) * sizeof(uint32_t));
        }
    }
    else {
        buf = PyMem_Realloc(a->a_fbinit, (size_t)ncap * sizeof(uint32_t));
    }
    if (buf == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    a->a_fbinit = buf;
    *fb_cap = ncap;
    return SUCCESS;
}

/* Place the feedback entries, in the units of pycore_ir.h: entry 0 is the
 * header, the others follow in the order of FB_CLASS_*, each in source
 * order, as long as they end by IR_FB_UNITS_MAX.  Sites past that share
 * entry 0, which never specialises and keeps no operand; their arms run
 * the generic path.  a_fbinit gets one word per entry, in order of address.
 * The entries are placed in order from the start of the vector, then
 * counted up toward entry 0 (IR_FB_SHARED), which ends it. */
static int
place_entries(struct assembler *a, _PyRegCfg *cfg,
              const fb_site *sites, int nsites, int has_back_edge)
{
    if (a->a_fbinit != a->a_fbinit_buf) {
        PyMem_Free(a->a_fbinit);
    }
    a->a_fbinit = a->a_fbinit_buf;
    if (nsites == 0) {
        a->a_nfb = 0;
        return SUCCESS;
    }
    int fb_cap = ASM_FB_STACK;
    RETURN_IF_ERROR(fbinit_ensure(a, &fb_cap, nsites + 1));
    uint32_t *fbinit = a->a_fbinit;
    _PyRegOp *const ops = cfg->ops;

    if (!has_back_edge) {
        uint32_t unit = IR_FB_FIRST_UNIT;
        int nfb = 1;
        for (int s = 0; s < nsites; s++) {
            _PyRegOp *op = &ops[sites[s].op_idx];
            const _PyIRFormat *fmt = _PyIR_FormatOf(op->handler);
            uint32_t size = fmt->fb_size >> IR_FB_UNIT_SHIFT;
            if (unit + size <= IR_FB_UNITS_MAX) {
                int arg = 0;
                if (fmt->imm == _PyIR_LOC_FBARG) {
                    arg = handler_oparg(cfg, op, fmt);
                    if (arg < 0 || arg > 0xFFFF) {
                        return too_large("oparg", arg);
                    }
                }
                fbinit[nfb++] = _PyIR_FBINIT(fmt->fb_kind, unit, arg);
                op->fb = (int)unit;
                unit += size;
                continue;
            }
            op->fb = IR_FB_SHARED;
        }
        if (nfb > 1) {
            uint32_t total = unit;
            fbinit[0] = _PyIR_FBINIT(FB_COUNTER, IR_FB_SHARED, total);
            int delta = IR_FB_SHARED - (int)total;
            for (int i = 1; i < nfb; i++) {
                uint32_t word = fbinit[i];
                fbinit[i] = _PyIR_FBINIT(_PyIR_FBINIT_KIND(word),
                                         _PyIR_FBINIT_FIELD(word) - total
                                         + IR_FB_SHARED,
                                         _PyIR_FBINIT_ARG(word));
            }
            for (int s = 0; s < nsites; s++) {
                _PyRegOp *op = &ops[sites[s].op_idx];
                if (op->fb > 0 && op->fb < IR_FB_SHARED) {
                    op->fb += delta;
                }
            }
        }
        a->a_nfb = nfb > 1 ? nfb : 0;
        return SUCCESS;
    }

    enum { PLACE_BLK_STACK = 128 };
    char blk_buf[PLACE_BLK_STACK + 1];
    int blk_heap = (cfg->nblocks > PLACE_BLK_STACK);
    char *blk_in_loop = blk_heap ? PyMem_Calloc(cfg->nblocks + 1, 1) : blk_buf;
    if (blk_in_loop == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    if (!blk_heap) {
        memset(blk_in_loop, 0, (size_t)(cfg->nblocks + 1));
    }
    int res = ERROR;
    if (mark_loop_blocks(cfg, blk_in_loop) < 0) {
        goto done;
    }
    int n_loop = 0;
    for (int s = 0; s < nsites; s++) {
        n_loop += blk_in_loop[sites[s].blk_idx];
    }
    uint32_t unit = IR_FB_FIRST_UNIT;
    int nfb = 1;
    int c_start = n_loop ? FB_CLASS_LOOP : FB_CLASS_OTHER;
    int c_end = (n_loop < nsites) ? FB_NCLASSES : FB_CLASS_OTHER;
    for (int c = c_start; c < c_end; c++) {
        char want_loop = (c == FB_CLASS_LOOP);
        for (int s = 0; s < nsites; s++) {
            if (blk_in_loop[sites[s].blk_idx] != want_loop) {
                continue;
            }
            _PyRegOp *op = &ops[sites[s].op_idx];
            const _PyIRFormat *fmt = _PyIR_FormatOf(op->handler);
            uint32_t size = fmt->fb_size >> IR_FB_UNIT_SHIFT;
            if (unit + size <= IR_FB_UNITS_MAX) {
                int arg = 0;
                if (fmt->imm == _PyIR_LOC_FBARG) {
                    arg = handler_oparg(cfg, op, fmt);
                    if (arg < 0 || arg > 0xFFFF) {
                        too_large("oparg", arg);
                        goto done;
                    }
                }
                fbinit[nfb++] = _PyIR_FBINIT(fmt->fb_kind, unit, arg);
                op->fb = (int)unit;
                unit += size;
                continue;
            }
            op->fb = IR_FB_SHARED;
        }
    }
    // Entry 0 exists only with others
    if (nfb > 1) {
        uint32_t total = unit;
        fbinit[0] = _PyIR_FBINIT(FB_COUNTER, IR_FB_SHARED, total);
        int delta = IR_FB_SHARED - (int)total;
        for (int i = 1; i < nfb; i++) {
            uint32_t word = fbinit[i];
            fbinit[i] = _PyIR_FBINIT(_PyIR_FBINIT_KIND(word),
                                     _PyIR_FBINIT_FIELD(word) - total
                                     + IR_FB_SHARED,
                                     _PyIR_FBINIT_ARG(word));
        }
        for (int s = 0; s < nsites; s++) {
            _PyRegOp *op = &ops[sites[s].op_idx];
            if (op->fb > 0 && op->fb < IR_FB_SHARED) {
                op->fb += delta;
            }
        }
    }
    a->a_nfb = nfb > 1 ? nfb : 0;
    res = SUCCESS;
done:
    if (blk_heap) {
        PyMem_Free(blk_in_loop);
    }
    return res;
}

/* Relax FOR_ITER, SEND, and conditional branches whose target exceeds a
 * 12-bit distance.  Only called when the initial layout from prepare_words()
 * exceeds _PyIR_MaxForward. */
static int
relax_layout(struct assembler *a, _PyRegCfg *cfg)
{
    for (;;) {
        if (a->a_nwords > IR_CD_MAX) {
            // Jump targets would not fit
            return too_large("word count", a->a_nwords);
        }
        if (a->a_nwords <= _PyIR_MaxForward) {
            return SUCCESS;
        }
        int changed = 0;
        for (int i = 0; i < cfg->nops; i++) {
            _PyRegOp *op = &cfg->ops[i];
            // A deleted or elided op has no word, and no handler to ask
            if (op->nwords == 0) {
                continue;
            }
            const _PyIRFormat *fmt = _PyIR_FormatOf(op->handler);
            if (fmt->target == _PyIR_LOC_C || fmt->target == _PyIR_LOC_D) {
                // A conditional register instruction whose target a
                // 12-bit distance cannot reach: it jumps to a word that
                // jumps to the target, and the fall-through word jumps over
                // that one (RELAXED_BRANCH_WORDS)
                int distance = jump_target(cfg, op) - (op->word + 1);
                if (op->nwords == 1 + fmt->fixed_words
                    && (distance > _PyIR_MaxForward
                        || distance < IR_MIN_DISTANCE)) {
                    op->nwords = (int16_t)(RELAXED_BRANCH_WORDS + fmt->fixed_words);
                    changed = 1;
                }
                continue;
            }
            if ((!IS_FOR_ITER(op) && !IS_SEND(op)) || op->nwords > 1) {
                continue;
            }
            int distance = jump_target(cfg, op) - (op->word + 1);
            if (distance > _PyIR_MaxForward) {
                op->nwords = IS_FOR_ITER(op)
                    ? RELAXED_FOR_ITER_WORDS : RELAXED_SEND_WORDS;
                changed = 1;
            }
        }
        if (!changed) {
            return SUCCESS;
        }
        int word = START_WORDS;
        for (int b = 0; b < cfg->nblocks; b++) {
            _PyRegBlock *blk = &cfg->blocks[b];
            blk->word = word;
            for (int i = blk->start; i < blk->end; i++) {
                cfg->ops[i].word = word;
                word += cfg->ops[i].nwords;
            }
        }
        a->a_nwords = word;
    }
}

/* The family of the arm that handler names, or -1 (an operand word's
 * low bits are no handler) */
static inline int
handler_family(int handler)
{
    if (handler < ROP_FIRST_HANDLER || handler >= ROP_FIRST_HANDLER + ROP_NUM_ARMS) {
        return -1;
    }
    assert(_PyRop_Arms[handler - ROP_FIRST_HANDLER].handler == handler);
    return _PyRop_Arms[handler - ROP_FIRST_HANDLER].family;
}

/* Encode a reachable register op into its head IR word. */
static int
encode(_PyRegCfg *cfg, _PyRegOp *op, const _PyIRFormat *fmt, _PyIRWord *word)
{
    _PyRegSlots slots;
    _PyRegCfg_OpSlotsInline(cfg, op, &slots);
    if (IS_SEND(op) || IS_CLEANUP_THROW(op)) {
        int comp_idx = _PyRegCfg_OpCold(cfg, op)->completion;
        if (comp_idx) {
            _PyRegOp *comp = &cfg->ops[comp_idx - 1];
            _PyRegSlots completed;
            _PyRegCfg_OpSlotsInline(cfg, comp, &completed);
            slots.out[0] = completed.out[0];
        }
    }
    int oparg = handler_oparg(cfg, op, fmt);
    uint32_t fields[4];
    int ndst = 0;
    for (int r = 0; r < 4; r++) {
        int role = _PyRegCfg_ArmRole(fmt, r);
        assert(role < _PyIR_ROLE_SRC + 4);
        int value;
        switch (role) {
            case _PyIR_ROLE_NONE:
                fields[r] = 0;
                continue;
            case _PyIR_ROLE_IMM:
            case _PyIR_ROLE_LOCAL_IN:
            case _PyIR_ROLE_LOCAL_OUT:
            case _PyIR_ROLE_LOCAL_CLEAR:
            case _PyIR_ROLE_LOCAL_MOVE:
            case _PyIR_ROLE_CELL:
                fields[r] = (uint32_t)oparg;
                continue;
            case _PyIR_ROLE_DST:
                value = slots.out[ndst++];
                break;
            case _PyIR_ROLE_GROUP:
                value = slots.base;
                break;
            case _PyIR_ROLE_FB:
                value = op->fb > 0 ? op->fb : IR_FB_SHARED;
                break;
            default:
                assert(role >= _PyIR_ROLE_SRC && role < _PyIR_ROLE_SRC + 4);
                value = slots.in[role - _PyIR_ROLE_SRC];
                break;
        }
        assert((unsigned)value <= IR_FIELD_MAX);
        fields[r] = (uint32_t)value;
    }
    if (fmt->target != _PyIR_LOC_NONE) {
        // A register instruction's target, a signed distance in the fields
        // its encoding gives it; the oparg, if any, has its own field
        // A relaxed branch takes the second jump, which follows the
        // operand words and the first jump
        int64_t distance = op->nwords > 1 + fmt->fixed_words
            ? (int64_t)(1 + fmt->fixed_words)
            : (int64_t)jump_target(cfg, op) - (int64_t)(op->word + 1);
        if (fmt->target == _PyIR_LOC_ABC) {
            if (distance < INT32_MIN || distance > INT32_MAX) {
                return too_large("distance", (int)distance);
            }
            uint32_t u = (uint32_t)(int32_t)distance;
            fields[0] = u & IR_FIELD_MAX;
            fields[1] = (u >> 12) & IR_FIELD_MAX;
            fields[2] = (u >> 24) & 0xFF;
        }
        else if (fmt->target == _PyIR_LOC_AB) {
            if (distance < -(1 << 23) || distance >= (1 << 23)) {
                return too_large("distance", (int)distance);
            }
            fields[0] = (uint32_t)distance & IR_FIELD_MAX;
            fields[1] = ((uint32_t)distance >> 12) & IR_FIELD_MAX;
        }
        else {
            if (distance < -(1 << 11) || distance >= (1 << 11)) {
                return too_large("distance", (int)distance);
            }
            fields[fmt->target - _PyIR_LOC_A] = (uint32_t)distance & IR_FIELD_MAX;
        }
        if (fmt->imm >= _PyIR_LOC_A && fmt->imm <= _PyIR_LOC_D) {
            if (oparg < 0 || oparg > IR_FIELD_MAX) {
                return too_large("oparg", oparg);
            }
            fields[fmt->imm - _PyIR_LOC_A] = (uint32_t)oparg;
        }
    }
    else if (fmt->imm == _PyIR_LOC_CD || fmt->imm == _PyIR_LOC_BC ||
             fmt->imm == _PyIR_LOC_AB) {
        if (oparg < 0 || oparg > IR_CD_MAX) {
            return too_large("oparg", oparg);
        }
        int low = fmt->imm == _PyIR_LOC_CD ? 2 : fmt->imm == _PyIR_LOC_BC ? 1 : 0;
        fields[low] = oparg & IR_FIELD_MAX;
        fields[low + 1] = oparg >> 12;
    }
    else if (fmt->imm >= _PyIR_LOC_A && fmt->imm <= _PyIR_LOC_D) {
        int r = fmt->imm - _PyIR_LOC_A;
        if (fmt->flags & _PyIR_FORWARD) {
            // A signed distance
            if (oparg < IR_MIN_DISTANCE || oparg > IR_MAX_FORWARD) {
                return too_large("distance", oparg);
            }
            fields[r] = (uint32_t)oparg & IR_FIELD_MAX;
        }
        else if (oparg < 0 || oparg > IR_FIELD_MAX) {
            return too_large("oparg", oparg);
        }
    }
    int flags = _PyIR_CALL_SHAPED(fmt->operands) ? call_role_flags(op) : 0;
    *word = IR_WORD(op->handler | flags,
                    fields[0], fields[1], fields[2], fields[3]);
    // A statically selected arm that refines a list has the length it
    // declares (an adaptive family's entry admits every word)
    assert(_PyRop_ArmAdmits(op->handler, *word));
    return SUCCESS;
}

/* The trailing jump at word index `at` to word index `target`: a signed
 * 32-bit distance from the next word, in fields A, B, and the low byte of C
 * (FarHead, _PyIR_LOC_ABC) as every Jump arm has it. */
static inline int
jump_word(int at, int target, _PyIRWord *out)
{
    int64_t distance = (int64_t)target - (int64_t)(at + 1);
    if (distance < INT32_MIN || distance > INT32_MAX) {
        return too_large("distance", (int)distance);
    }
    uint32_t u = (uint32_t)(int32_t)distance;
    *out = IR_WORD(ROP_HANDLER_Jump_Trailing, u & IR_FIELD_MAX,
                   (u >> 12) & IR_FIELD_MAX, (u >> 24) & 0xFF, 0);
    return SUCCESS;
}

/* The words, pcmap and the feedback table, in a->a_words, a->a_pcmap and
 * a->a_fbinit.  Return words receive their slot layout here. */
static int
assemble_words(struct assembler *a, _PyRegCfg *cfg, PyObject *consts,
               int nfixed, int nslots, int code_flags,
               int *has_source_only, int *has_delegated, int *has_except)
{
    if (nslots > IR_MAX_SLOTS) {
        PyErr_Format(PyExc_RuntimeError,
                     "too many local variables and temporaries in function "
                     "(needs %d slots, limit %d)", nslots, IR_MAX_SLOTS);
        return ERROR;
    }
    fb_site fb_sites_buf[ASM_FB_STACK];
    fb_site *fb_sites = fb_sites_buf;
    int n_fb_sites = 0;
    int fb_sites_cap = ASM_FB_STACK;
    int has_back_edge = 0;
    int has_wide_kwnames = 0;
    int prep_err = prepare_words(a, cfg, consts, code_flags,
                                 &fb_sites, fb_sites_buf,
                                 &n_fb_sites, &fb_sites_cap,
                                 &has_back_edge, has_source_only,
                                 has_delegated, has_except,
                                 &has_wide_kwnames);
    if (prep_err == SUCCESS) {
        prep_err = place_entries(a, cfg, fb_sites, n_fb_sites, has_back_edge);
    }
    if (fb_sites != fb_sites_buf) {
        PyMem_Free(fb_sites);
    }
    RETURN_IF_ERROR(prep_err);
    if (a->a_nwords > _PyIR_MaxForward) {
        RETURN_IF_ERROR(relax_layout(a, cfg));
    }

    int nwords = Py_MAX(a->a_nwords, 1);
    if (!*has_except && !*has_source_only && !cfg->has_save_local &&
        !has_wide_kwnames)
    {
        size_t snwords = (size_t)nwords;
        size_t nfb = (size_t)a->a_nfb;
        size_t nconst = (size_t)cfg->nconst;
        size_t ir_size = ALIGN8(sizeof(_PyCodeIR))
            + ALIGN8(snwords * sizeof(_PyIRWord))
            + ALIGN8(nconst * sizeof(PyValueBorrow))
            + ALIGN8(snwords * sizeof(uint32_t))
            + ALIGN8(nfb * sizeof(uint32_t));
        char *block = PyMem_Malloc(ir_size);
        if (block == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
        _PyCodeIR *ir = (_PyCodeIR *)block;
        char *p = block + ALIGN8(sizeof(_PyCodeIR));
        ir->words = (_PyIRWord *)p;
        p += ALIGN8(snwords * sizeof(_PyIRWord));
        ir->const_values = (PyValueBorrow *)p;
        p += ALIGN8(nconst * sizeof(PyValueBorrow));
        ir->pcmap = (uint32_t *)p;
        p += ALIGN8(snwords * sizeof(uint32_t));
        ir->fbinit = (uint32_t *)p;
        p += ALIGN8(nfb * sizeof(uint32_t));
        ir->exceptions = (uint8_t *)p;
        ir->records = (uint8_t *)p;
        ir->positions = (uint8_t *)p;
        ir->recipes = (int32_t *)p;
        ir->scopes = NULL;
        ir->nscopes = 0;
        ir->wide_kwnames = NULL;
        ir->nwide_kwnames = 0;
        ir->nbytes = (uint32_t)ir_size;
        a->a_direct_ir = ir;
        a->a_words = ir->words;
        a->a_pcmap = ir->pcmap;
    }
    else if (nwords <= ASM_WORDS_STACK) {
        a->a_words = a->a_words_buf;
        a->a_pcmap = a->a_pcmap_buf;
    }
    else {
        a->a_words = PyMem_Malloc((size_t)nwords * sizeof(_PyIRWord));
        a->a_pcmap = PyMem_Malloc((size_t)nwords * sizeof(uint32_t));
        if (a->a_words == NULL || a->a_pcmap == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
    }
    _PyIRWord *words = a->a_words;
    uint32_t *pcmap = a->a_pcmap;
    assert(_PyIR_FormatOf(ROP_HANDLER_Start_Frame)->target == _PyIR_LOC_A);
    words[0] = IR_WORD(ROP_HANDLER_Start_Frame, 1, 0, 0, 0);
    pcmap[0] = 0;
    int first_pcmap_set = 0;

    int ret_nconst = cfg->nconst;
    int ret_nlocals = ret_nconst > 0 ? cfg->const_first : nfixed - 1;
    assert(ret_nlocals <= IR_FIELD_MAX && ret_nconst <= IR_FIELD_MAX);
    _PyIRWord ret_fields = (_PyIRWord)ret_nlocals << 28 | (_PyIRWord)ret_nconst << 40;
    _PyIRWord ret_mask = (_PyIRWord)IR_FIELD_MAX << 28 | (_PyIRWord)IR_FIELD_MAX << 40;

    for (int b = 0; b < cfg->nblocks; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        for (int i = blk->start; i < blk->end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            int nw = op->nwords;
            if (nw == 0) {
                continue;
            }
            int w = op->word;
            if (a->a_first_traceable < 0 && is_resume_word(op->opcode) &&
                (op->oparg & RESUME_OPARG_LOCATION_MASK) != RESUME_AT_GEN_EXPR_START)
            {
                a->a_first_traceable = w;
            }
            uint32_t srcoff = (uint32_t)cfg->op_cold[i].srcoff;
            if (!first_pcmap_set) {
                pcmap[0] = srcoff;
                first_pcmap_set = 1;
            }
            pcmap[w] = srcoff;
            if (nw > 1) {
                for (int j = 1; j < nw; j++) {
                    pcmap[w + j] = srcoff;
                }
            }
            const _PyIRFormat *fmt = _PyIR_FormatOf(op->handler);
            if (fmt->operands == _PyIR_OPERANDS_SPANS) {
                RETURN_IF_ERROR(encode_spans(cfg, op, fmt, &words[w]));
                if (fmt->fixed_words) {
                    // The feedback entry of a span word that has no head field
                    // left for it (SuperMethod)
                    words[w + 1] = (_PyIRWord)(op->fb > 0 ? op->fb : IR_FB_SHARED);
                }
                continue;
            }
            RETURN_IF_ERROR(encode(cfg, op, fmt, &words[w]));
            if (handler_family(op->handler) == ROP_FAMILY_Return) {
                words[w] = (words[w] & ~ret_mask) | ret_fields;
            }
            if (_PyIR_CALL_SHAPED(fmt->operands)) {
                encode_operand_words(cfg, op, &words[w + 1]);
                if (op->opcode == ROP_OP_CallKw_Generic) {
                    int kw = _PyRegCfg_OpCold(cfg, op)->kwnames;
                    if (kw > 0 && (uint32_t)(kw - 1) >= IR_FIELD_MAX) {
                        struct _PyIRWideKwNames entry = {
                            .word = (uint32_t)w,
                            .const_idx = (uint32_t)(kw - 1),
                        };
                        RETURN_IF_ERROR(buffer_write(&a->a_wide_kwnames, &entry,
                                                     sizeof(entry)));
                    }
                }
            }
            else if (fmt->fixed_words) {
                // P0 of the first operand word is the feedback entry
                words[w + 1] = (_PyIRWord)(op->fb > 0 ? op->fb : IR_FB_SHARED);
                if (nw > 1 + fmt->fixed_words) {
                    // A relaxed branch: its fall-through word jumps over
                    // the second jump, which goes to the target
                    int k = fmt->fixed_words;
                    RETURN_IF_ERROR(jump_word(w + 1 + k, w + RELAXED_BRANCH_WORDS + k,
                                              &words[w + 1 + k]));
                    RETURN_IF_ERROR(jump_word(w + 2 + k, jump_target(cfg, op),
                                              &words[w + 2 + k]));
                }
            }
            else if (nw > 1) {
                int exit = jump_target(cfg, op);
                if (IS_FOR_ITER(op)) {
                    RETURN_IF_ERROR(jump_word(w + 1, w + RELAXED_FOR_ITER_WORDS,
                                              &words[w + 1]));
                    RETURN_IF_ERROR(jump_word(w + 2, exit, &words[w + 2]));
                }
                else if (fmt->target != _PyIR_LOC_NONE) {
                    // The branch reaches the second jump; the word after the
                    // branch skips it
                    RETURN_IF_ERROR(jump_word(w + 1, w + RELAXED_BRANCH_WORDS,
                                              &words[w + 1]));
                    RETURN_IF_ERROR(jump_word(w + 2, exit, &words[w + 2]));
                }
                else {
                    assert(IS_SEND(op));
                    RETURN_IF_ERROR(jump_word(w + 1, w + RELAXED_SEND_WORDS,
                                              &words[w + 1]));
                    RETURN_IF_ERROR(jump_word(w + 2, exit, &words[w + 2]));
                }
            }
        }
    }
    return SUCCESS;
}

/* Move the arrays of a into one allocation, the _PyCodeIR of the code */
static int
make_ir(struct assembler *a, _PyRegCfg *cfg, int nfixed, int nslots,
        _PyCodeIR **result)
{
    // The size and count limits of the fields are far below 2**32
    size_t nwords = (size_t)a->a_nwords;
    size_t nfb = (size_t)a->a_nfb;
    size_t nconst = (size_t)cfg->nconst;
    size_t nexc = a->a_exceptions.size;
    size_t nrecords = a->a_records.size / _PyIR_RECOVERY_RECORD;
    size_t nrecipes = a->a_recipes.size / sizeof(int32_t);
    size_t nscopes = (size_t)a->a_nscopes;
    size_t nwide_kw = a->a_wide_kwnames.size / sizeof(struct _PyIRWideKwNames);
    _PyCodeIR *ir;
    size_t size;
    if (a->a_direct_ir != NULL) {
        assert(nexc == 0 && nrecords == 0 && nrecipes == 0 &&
               nscopes == 0 && nwide_kw == 0);
        ir = a->a_direct_ir;
        size = (size_t)ir->nbytes;
        if (nconst) {
            memcpy(ir->const_values, cfg->const_values,
                   nconst * sizeof(PyValueBorrow));
        }
        if (nfb) {
            memcpy(ir->fbinit, a->a_fbinit, nfb * sizeof(uint32_t));
        }
    }
    else {
        size = ALIGN8(sizeof(_PyCodeIR))
            + ALIGN8(nwords * sizeof(_PyIRWord))
            + ALIGN8(nconst * sizeof(PyValueBorrow))
            + ALIGN8(nwords * sizeof(uint32_t))
            + ALIGN8(nfb * sizeof(uint32_t))
            + ALIGN8(nexc)
            + ALIGN8(nrecords * _PyIR_RECOVERY_RECORD)
            + ALIGN8(nrecords * _PyIR_POSITION_RECORD)
            + ALIGN8(nrecipes * sizeof(int32_t))
            + ALIGN8(nscopes * sizeof(_PyIRScope))
            + ALIGN8(nwide_kw * sizeof(struct _PyIRWideKwNames));
        char *block = PyMem_Malloc(size);
        if (block == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
        ir = (_PyCodeIR *)block;
        char *p = block + ALIGN8(sizeof(_PyCodeIR));
        ir->words = (_PyIRWord *)p;
        memcpy(p, a->a_words, nwords * sizeof(_PyIRWord));
        p += ALIGN8(nwords * sizeof(_PyIRWord));
        ir->const_values = (PyValueBorrow *)p;
        if (nconst) {
            memcpy(p, cfg->const_values, nconst * sizeof(PyValueBorrow));
        }
        p += ALIGN8(nconst * sizeof(PyValueBorrow));
        ir->pcmap = (uint32_t *)p;
        memcpy(p, a->a_pcmap, nwords * sizeof(uint32_t));
        p += ALIGN8(nwords * sizeof(uint32_t));
        ir->fbinit = (uint32_t *)p;
        if (nfb) {
            memcpy(p, a->a_fbinit, nfb * sizeof(uint32_t));
        }
        p += ALIGN8(nfb * sizeof(uint32_t));
        ir->exceptions = (uint8_t *)p;
        if (nexc) {
            memcpy(p, a->a_exceptions.data, nexc);
        }
        p += ALIGN8(nexc);
        ir->records = (uint8_t *)p;
        if (nrecords) {
            memcpy(p, a->a_records.data, nrecords * _PyIR_RECOVERY_RECORD);
        }
        p += ALIGN8(nrecords * _PyIR_RECOVERY_RECORD);
        ir->positions = (uint8_t *)p;
        if (nrecords) {
            memcpy(p, a->a_positions.data, nrecords * _PyIR_POSITION_RECORD);
        }
        p += ALIGN8(nrecords * _PyIR_POSITION_RECORD);
        ir->recipes = (int32_t *)p;
        if (nrecipes) {
            memcpy(p, a->a_recipes.data, nrecipes * sizeof(int32_t));
        }
        p += ALIGN8(nrecipes * sizeof(int32_t));
        if (nscopes) {
            ir->scopes = (_PyIRScope *)p;
            memcpy(p, a->a_scopes, nscopes * sizeof(_PyIRScope));
            p += ALIGN8(nscopes * sizeof(_PyIRScope));
        }
        else {
            ir->scopes = NULL;
        }
        if (nwide_kw) {
            ir->wide_kwnames = (struct _PyIRWideKwNames *)p;
            memcpy(p, a->a_wide_kwnames.data,
                   nwide_kw * sizeof(struct _PyIRWideKwNames));
        }
        else {
            ir->wide_kwnames = NULL;
        }
    }
    ir->nscopes = (uint32_t)nscopes;
    ir->nwide_kwnames = (uint32_t)nwide_kw;
    ir->nrecipes = (uint32_t)nrecipes;
    ir->nwords = (uint32_t)nwords;
    ir->nfixed = (uint32_t)nfixed;
    ir->nslots = (uint32_t)nslots;
    ir->nfeedback = (uint32_t)nfb;
    ir->nconst = (uint32_t)nconst;
    ir->const_first = (uint32_t)cfg->const_first;
    ir->nexceptions = (uint32_t)nexc;
    ir->nrecords = (uint32_t)nrecords;
    ir->nbytes = (uint32_t)size;
    ir->exec_words = NULL;
    ir->flags = cfg->virtual_kwargs ? _PyIR_CODE_VIRTUAL_KWARGS : 0;
    /* The entry RESUME starts the code's execution, past the prefix of a
     * generator */
    ir->first_traceable = a->a_first_traceable >= 0
        ? (uint32_t)a->a_first_traceable : ir->nwords;
    if (a->a_direct_ir != NULL) {
        a->a_direct_ir = NULL;
        a->a_words = NULL;
        a->a_pcmap = NULL;
    }
    *result = ir;
    return SUCCESS;
}

/* The shape of a delegation loop, which the chain walks of the generator
 * transfers (_PyRop_EnterChain, _PyRop_SuspendChain, Python/ceval_shared.h)
 * rely on and do not test: each chain(resume) word (YieldFrom.Delegated)
 * follows its one-word Send, directly or past the two jumps of a relaxed
 * Send (RELAXED_SEND_WORDS), whose value home is the word's value and
 * resume homes, a temporary; it is followed by a one-word Resume and the
 * Jump.Direct back to that Send.  A walk enters a level only at a Send
 * directly before the word, which it tests.  Words change arm only within
 * their family and their fields never change, so the shape holds for the
 * code's life.  The translator makes it from the compiler's SEND,
 * YIELD_VALUE 1, RESUME and JUMP_BACKWARD_NO_INTERRUPT; a code without it
 * does not lower. */
static int
check_delegation_loops(const _PyIRWord *words, int nwords)
{
    for (int i = 0; i < nwords; i += _PyIR_WordLength(words[i])) {
        _PyIRWord w = words[i];
        if (IR_HANDLER(w) != ROP_HANDLER_YieldFrom_Delegated) {
            continue;
        }
        int s = -1;
        if (i >= 1 && handler_family(IR_HANDLER(words[i - 1])) == ROP_FAMILY_Send) {
            s = i - 1;
        }
        else if (i >= RELAXED_SEND_WORDS &&
                 handler_family(IR_HANDLER(words[i - RELAXED_SEND_WORDS])) == ROP_FAMILY_Send &&
                 IR_HANDLER(words[i - 2]) == ROP_HANDLER_Jump_Trailing &&
                 IR_HANDLER(words[i - 1]) == ROP_HANDLER_Jump_Trailing) {
            s = i - RELAXED_SEND_WORDS;
        }
        _PyIRWord jump = i + 2 < nwords ? words[i + 2] : 0;
        int ok = s >= 0 && _PyIR_WordLength(words[s]) == 1 &&
            i + 2 < nwords &&
            handler_family(IR_HANDLER(words[i + 1])) == ROP_FAMILY_Resume &&
            _PyIR_WordLength(words[i + 1]) == 1 &&
            IR_HANDLER(jump) == ROP_HANDLER_Jump_Direct &&
            i + 3 + _PyIR_FormatDistance(_PyIR_FormatOf(ROP_HANDLER_Jump_Direct), jump) == s &&
            !(w & IR_F_LOCAL_A) &&
            IR_A(w) == IR_B(w) && IR_B(words[s]) + 2 == IR_B(w);
        if (!ok) {
            PyErr_Format(PyExc_SystemError,
                         "delegation loop at word %d is not a chain's shape", i);
            return ERROR;
        }
    }
    return SUCCESS;
}

int
_PyIR_Assemble(PyCodeObject *co, _PyRegCfg *cfg, _PyCodeIR **result)
{
    struct assembler a;
    assemble_init(&a);
    PyObject *consts = co->co_consts;
    int res = _PyRegCfg_AssignConstSlots(cfg, consts);
    // The hidden constant slots and the discard slot are fixed, with the
    // locals, cells and free variables
    int nfixed = cfg->nlocalsplus;
    // A frame has a scratch slot even where nothing is pushed
    int nslots = nfixed + Py_MAX(cfg->ntemps, 1);
    int has_source_only = 0;
    int has_delegated = 0;
    int has_except = 0;
    if (res == SUCCESS) {
        res = assemble_words(&a, cfg, consts, nfixed, nslots, co->co_flags,
                             &has_source_only, &has_delegated, &has_except);
    }
    if (res == SUCCESS && has_delegated) {
        res = check_delegation_loops(a.a_words, a.a_nwords);
    }
    if (res == SUCCESS && has_except) {
        res = assemble_exception_table(&a, cfg);
    }
    if (res == SUCCESS && has_source_only) {
        res = assemble_source_map(&a, cfg);
    }
    if (res == SUCCESS && cfg->has_save_local) {
        res = _PyRegCfg_BuildScopes(cfg, a.a_words, a.a_nwords, nfixed, nslots,
                                    &a.a_scopes, &a.a_nscopes);
    }
    if (res == SUCCESS) {
        res = make_ir(&a, cfg, nfixed, nslots, result);
    }
    assemble_free(&a);
    return res;
}

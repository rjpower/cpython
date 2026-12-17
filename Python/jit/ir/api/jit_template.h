/* The arms' templates, shared by the log compiler (Python/trace_expand.c)
   and its evaluation mode (Python/trace_eval.c).

   Python/generated_trace_templates.h declares the tables; the file that
   defines _PyTRACE_TPL_TABLES before including this one defines them. */

#ifndef Py_TRACE_TEMPLATE_H
#define Py_TRACE_TEMPLATE_H

#include "pycore_attr_recipe.h"     // _PyAttr_SHAPES_BUILT, _PyAttr_GIL_BUILT
#include "pycore_call.h"            // _Py_METH_CALL_FLAGS, _Py_CALL_*, constants of the templates
#include "pycore_dict.h"            // PyDictValues, PyDictKeysObject, DICT_KEYS_*
#include "pycore_feedback.h"        // _PyRop_ClassifyCallLogged
#include "pycore_frame.h"           // _PyGen_CLAIM_BOUND, a constant of the templates
#include "pycore_interpframe.h"     // FRAME_SPECIALS_SIZE
#include "pycore_rop_metadata.h"    // _PY_ROP_PARK, ROP_FIRST_HANDLER, ROP_NUM_ARMS
#include "pycore_setobject.h"       // _PySET_LINEAR_PROBES
#include "generated_jit_templates.h"

static inline const _PyTraceTpl *
template_of(int handler)
{
    if (handler < ROP_FIRST_HANDLER || handler >= ROP_FIRST_HANDLER + ROP_NUM_ARMS) {
        return NULL;
    }
    return &_PyTrace_Templates[handler - ROP_FIRST_HANDLER];
}

#define TPL_OP(t, i) (&_PyTrace_TplOps[(t)->ops + (i)])
#define TPL_ARG(t, op, i) (&_PyTrace_TplArgs[(t)->args + (op)->args + (i)])
#define TPL_EDGE(t, i) (&_PyTrace_TplEdges[(t)->edges + (i)])
#define TPL_EDGE_ARG(t, e, i) (&_PyTrace_TplArgs[(t)->args + (e)->args + (i)])
#define TPL_BLOCK(t, i) (&_PyTrace_TplBlocks[(t)->blocks + (i)])
#define TPL_PARAM(t, b, i) (_PyTrace_TplParams[(t)->params + (b)->params + (i)])
#define TPL_VALUE(t, v) (_PyTrace_TplValues[(t)->values + (v)])
#define TPL_OPERAND(t, i) (&_PyTrace_TplOperands[(t)->operands + (i)])
#define TPL_WITNESS(t, i) (&_PyTrace_TplWitnesses[(t)->witnesses + (i)])

/* Bits [offset, offset + bits) of an instruction's words */
static inline uint64_t
field_bits(const _PyIRWord *w, int offset, int bits)
{
    uint64_t x = w[offset / 64] >> (offset % 64);
    return bits >= 64 ? x : x & ((UINT64_C(1) << bits) - 1);
}

/* Index of span operand i's first element among the word's spans */
static inline int
tpl_span_first(const _PyTraceTpl *t, const uint64_t *opd, int i)
{
    int first = 0;
    for (int p = TPL_OPERAND(t, i)->prior; p != _PyTRACE_TPL_NO_OPERAND;
         p = TPL_OPERAND(t, p)->prior) {
        first += (int)opd[p];
    }
    return first;
}

/* Frame slot of element j of span operand i of word */
static inline int
tpl_span_slot(const _PyTraceTpl *t, const uint64_t *opd,
              const _PyIRWord *word, int i, int j)
{
    const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
    return _PyIR_SpanElementAt(word, o->nhead, o->fixed,
                               tpl_span_first(t, opd, i) + j);
}

/* The name object of code at index i of its names (a template's NAME
 * argument, as _PyRop_NameAt() reads it) */
static inline PyObject *
_PyTrace_NameAt(PyCodeObject *code, uint64_t i)
{
    return _PyValue_AsKnownObjectBorrowPointer(PyTuple_GET_VALUE(code->co_names,
                                                                 (Py_ssize_t)i));
}

/* The most pending items and recipes of one word */
#define MAX_PENDING 32
#define MAX_RECIPES 8
#define MAX_RECIPE_FIELDS 8

/* A recipe (fb.MakeRecipe) of a word: its fields' values */
typedef struct {
    uint16_t field[MAX_RECIPE_FIELDS];
    _PyJitRef value[MAX_RECIPE_FIELDS];
    int n;
} tpl_recipe;

/* Whether evaluation mode (Python/trace_eval.c) can execute template op. */
extern int _PyTraceEval_CanRunRow(const _PyTraceTplOp *op);

#endif /* !Py_TRACE_TEMPLATE_H */

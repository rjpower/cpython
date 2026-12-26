/*
 * Pure immutable bytecode source analysis (_PyBcFacts) derived strictly from
 * co_code, co_linetable, and co_exceptiontable.
 *
 * Implements upstream CPython's exact branch topology (co_branches(), runtime
 * BRANCH_LEFT/BRANCH_RIGHT/JUMP coordinates, and END_ASYNC_FOR / async-for
 * comprehension rules), YIELD_VALUE anchor lookup, sorted line starts, and
 * bytecode evaluation-stack compatibility for frame.f_lineno jumps.
 *
 * Boundary invariant: this file must never reference Register IR state
 * (_PyCode_IR*, _co_exec, _PyCode_OffsetWord, _PyCode_WordOffset, or _PyIR_*).
 */

#include "Python.h"
#include "pycore_bytecode_source.h"
#include "pycore_code.h"            // _PyCode_CODE(), parse_varint()
#include "pycore_opcode_metadata.h" // _PyOpcode_Deopt, _PyOpcode_Caches
#include "pycore_opcode_utils.h"    // IS_CONDITIONAL_JUMP_OPCODE()

#include "opcode_ids.h"

#include <limits.h>
#include <stdlib.h>

/* ---- Bytecode instruction decoding ---- */

static inline size_t
align_up(size_t value, size_t alignment)
{
    assert(alignment > 0 && (alignment & (alignment - 1)) == 0);
    return (value + alignment - 1) & ~(alignment - 1);
}

/* Decode one instruction starting at code-unit index *u_ptr, consuming any
 * leading EXTENDED_ARG units. Advances *op_u_out to the opcode unit, *next_u_out
 * past any inline CACHE entries, and writes the full oparg to *oparg_out. */
static int
decode_inst(const _Py_CODEUNIT *units, int nunits, int start_u,
            int *op_u_out, int *next_u_out, uint32_t *oparg_out)
{
    int u = start_u;
    int opcode = _PyOpcode_Deopt[units[u].op.code];
    uint32_t oparg = 0;
    while (opcode == EXTENDED_ARG && u + 1 < nunits) {
        oparg = (oparg << 8) | units[u].op.arg;
        u++;
        opcode = _PyOpcode_Deopt[units[u].op.code];
    }
    oparg = (oparg << 8) | units[u].op.arg;
    int next_u = u + 1 + _PyOpcode_Caches[opcode];
    *op_u_out = u;
    *next_u_out = next_u;
    *oparg_out = oparg;
    return opcode;
}

/* Classify whether an END_ASYNC_FOR branch has a NOT_TAKEN instruction after
 * its END_SEND (true for `async for` statements, false for async comprehensions
 * which never fire BRANCH_LEFT in upstream CPython). */
static uint8_t
async_for_has_not_taken(const _Py_CODEUNIT *units, int nunits, int src_u)
{
    if (src_u < 0 || src_u >= nunits) {
        return 0;
    }
    int src_op = _PyOpcode_Deopt[units[src_u].op.code];
    int end_send_u = src_u;
    if (src_op == CLEANUP_THROW && src_u + 1 < nunits &&
        _PyOpcode_Deopt[units[src_u + 1].op.code] == END_SEND)
    {
        end_send_u = src_u + 1;
    }
    return (end_send_u + 1 < nunits &&
            _PyOpcode_Deopt[units[end_send_u + 1].op.code] == NOT_TAKEN) ? 1 : 0;
}

/* Populate a _PyBcBranch if the decoded instruction at op_u is a branch.
 * Uses upstream CPython's exact co_branches() formula for FOR_ITER,
 * POP_JUMP_IF_*, and END_ASYNC_FOR so co_branches() and runtime events
 * always agree. */
static bool
classify_branch(const _Py_CODEUNIT *units, int nunits,
                int op_u, int next_u, int opcode, uint32_t oparg,
                _PyBcBranch *out)
{
    switch (opcode) {
        case FOR_ITER: {
            int64_t dst_u = (int64_t)next_u + (int64_t)oparg;
            if (dst_u >= 0 && dst_u < (int64_t)nunits &&
                _PyOpcode_Deopt[units[dst_u].op.code] == END_FOR)
            {
                dst_u++;
            }
            if (dst_u >= 0 && dst_u < (int64_t)nunits &&
                _PyOpcode_Deopt[units[dst_u].op.code] == POP_ITER)
            {
                dst_u++;
            }
            PyBcPC right = (dst_u >= 0 && dst_u <= INT32_MAX)
                ? (PyBcPC){(int32_t)dst_u} : _PyBc_NO_PC;
            *out = (_PyBcBranch){
                .inst = {op_u},
                .src = {op_u},
                .left = {next_u},
                .right = right,
                .has_left = 1,
                .kind = _PY_BC_BRANCH_FOR_ITER,
            };
            return true;
        }
        case POP_JUMP_IF_FALSE:
        case POP_JUMP_IF_TRUE:
        case POP_JUMP_IF_NONE:
        case POP_JUMP_IF_NOT_NONE: {
            int left_u = next_u;
            if (left_u >= 0 && left_u < nunits &&
                _PyOpcode_Deopt[units[left_u].op.code] == NOT_TAKEN)
            {
                left_u++;
            }
            int64_t right_u = (int64_t)next_u + (int64_t)oparg;
            PyBcPC right = (right_u >= 0 && right_u <= INT32_MAX)
                ? (PyBcPC){(int32_t)right_u} : _PyBc_NO_PC;
            *out = (_PyBcBranch){
                .inst = {op_u},
                .src = {op_u},
                .left = {left_u},
                .right = right,
                .has_left = 1,
                .kind = _PY_BC_BRANCH_COND,
            };
            return true;
        }
        case END_ASYNC_FOR: {
            int64_t src_u = (int64_t)next_u - (int64_t)oparg;
            PyBcPC src = (src_u >= 0 && src_u <= INT32_MAX)
                ? (PyBcPC){(int32_t)src_u} : _PyBc_NO_PC;
            PyBcPC left = (src_u >= 0 && src_u <= (int64_t)INT32_MAX - 2)
                ? (PyBcPC){(int32_t)(src_u + 2)} : _PyBc_NO_PC;
            int src_i = (src_u >= 0 && src_u < (int64_t)nunits)
                ? (int)src_u : -1;
            *out = (_PyBcBranch){
                .inst = {op_u},
                .src = src,
                .left = left,
                .right = {next_u},
                .has_left = async_for_has_not_taken(units, nunits, src_i),
                .kind = _PY_BC_BRANCH_ASYNC_FOR,
            };
            return true;
        }
        default:
            return false;
    }
}

static bool
classify_anchor(int nunits, int start_u, int op_u, int next_u,
                int opcode, uint32_t oparg, _PyBcAnchor *out)
{
    if (opcode == YIELD_VALUE) {
        *out = (_PyBcAnchor){
            .start = {start_u},
            .op = {op_u},
            .target = _PyBc_NO_PC,
            .kind = _PY_BC_ANCHOR_YIELD_VALUE,
        };
        return true;
    }
    if (opcode == JUMP_FORWARD) {
        int64_t dst_u = (int64_t)next_u + (int64_t)oparg;
        if (dst_u >= 0 && dst_u <= (int64_t)nunits) {
            *out = (_PyBcAnchor){
                .start = {start_u},
                .op = {op_u},
                .target = {(int32_t)dst_u},
                .kind = _PY_BC_ANCHOR_JUMP,
            };
            return true;
        }
    }
    if (opcode == JUMP_BACKWARD) {
        int64_t dst_u = (int64_t)next_u - (int64_t)oparg;
        if (dst_u >= 0 && dst_u <= (int64_t)nunits) {
            *out = (_PyBcAnchor){
                .start = {start_u},
                .op = {op_u},
                .target = {(int32_t)dst_u},
                .kind = _PY_BC_ANCHOR_JUMP,
            };
            return true;
        }
    }
    return false;
}

static int
cmp_i32(const void *a, const void *b)
{
    int32_t va = *(const int32_t *)a;
    int32_t vb = *(const int32_t *)b;
    return (va > vb) - (va < vb);
}

/* ---- Flat-buffer _PyBcFacts construction ---- */

static void
count_code_facts(PyCodeObject *code, uint32_t *nbranches_out,
                 uint32_t *nanchors_out, uint32_t *nline_entries_out)
{
    const _Py_CODEUNIT *units = _PyCode_CODE(code);
    int nunits = (int)Py_SIZE(code);
    uint32_t nbranches = 0;
    uint32_t nanchors = 0;

    for (int u = 0; u < nunits; ) {
        int op_u, next_u;
        uint32_t oparg;
        int opcode = decode_inst(units, nunits, u, &op_u, &next_u, &oparg);
        _PyBcBranch br;
        if (classify_branch(units, nunits, op_u, next_u, opcode, oparg, &br)) {
            nbranches++;
        }
        _PyBcAnchor anc;
        if (classify_anchor(nunits, u, op_u, next_u, opcode, oparg, &anc)) {
            nanchors++;
        }
        u = next_u;
    }

    uint32_t nlines = 0;
    PyCodeAddressRange bounds;
    _PyCode_InitAddressRange(code, &bounds);
    int last_line = -1;
    while (_PyLineTable_NextAddressRange(&bounds)) {
        if (bounds.ar_line != last_line && bounds.ar_line != -1) {
            nlines++;
            last_line = bounds.ar_line;
        }
    }

    *nbranches_out = nbranches;
    *nanchors_out = nanchors;
    *nline_entries_out = nlines;
}

static int
compute_facts_layout(uint32_t nbranches, uint32_t nanchors, uint32_t nlines,
                     size_t *branches_off, size_t *anchors_off,
                     size_t *lines_off, size_t *total_out)
{
    size_t off = sizeof(_PyBcFacts);

    size_t a_br = _Alignof(_PyBcBranch);
    if (off > SIZE_MAX - a_br) {
        return -1;
    }
    off = align_up(off, a_br);
    *branches_off = off;
    if ((size_t)nbranches > (SIZE_MAX - off) / sizeof(_PyBcBranch)) {
        return -1;
    }
    off += (size_t)nbranches * sizeof(_PyBcBranch);

    size_t a_anc = _Alignof(_PyBcAnchor);
    if (off > SIZE_MAX - a_anc) {
        return -1;
    }
    off = align_up(off, a_anc);
    *anchors_off = off;
    if ((size_t)nanchors > (SIZE_MAX - off) / sizeof(_PyBcAnchor)) {
        return -1;
    }
    off += (size_t)nanchors * sizeof(_PyBcAnchor);

    size_t a_ln = _Alignof(int32_t);
    if (off > SIZE_MAX - a_ln) {
        return -1;
    }
    off = align_up(off, a_ln);
    *lines_off = off;
    if ((size_t)nlines > (SIZE_MAX - off) / sizeof(int32_t)) {
        return -1;
    }
    off += (size_t)nlines * sizeof(int32_t);

    *total_out = off;
    return 0;
}

int
_PyBc_FactsMeasure(PyCodeObject *code, size_t *size_out)
{
    uint32_t nbranches, nanchors, nlines;
    count_code_facts(code, &nbranches, &nanchors, &nlines);
    size_t b_off, a_off, l_off;
    return compute_facts_layout(nbranches, nanchors, nlines,
                                &b_off, &a_off, &l_off, size_out);
}

_PyBcFacts *
_PyBc_FactsInitInPlace(PyCodeObject *code, void *buf, size_t buf_size)
{
    uint32_t nbranches, nanchors, nline_entries;
    count_code_facts(code, &nbranches, &nanchors, &nline_entries);
    size_t b_off, a_off, l_off, total;
    if (compute_facts_layout(nbranches, nanchors, nline_entries,
                             &b_off, &a_off, &l_off, &total) < 0 ||
        total > buf_size)
    {
        return NULL;
    }

    char *base = (char *)buf;
    _PyBcFacts *facts = (_PyBcFacts *)base;
    facts->branches = nbranches ? (_PyBcBranch *)(base + b_off) : NULL;
    facts->nbranches = nbranches;
    facts->anchors = nanchors ? (_PyBcAnchor *)(base + a_off) : NULL;
    facts->nanchors = nanchors;
    facts->line_starts = nline_entries ? (int32_t *)(base + l_off) : NULL;
    facts->nlines = 0;

    const _Py_CODEUNIT *units = _PyCode_CODE(code);
    int nunits = (int)Py_SIZE(code);
    uint32_t bi = 0;
    uint32_t ai = 0;
    for (int u = 0; u < nunits; ) {
        int op_u, next_u;
        uint32_t oparg;
        int opcode = decode_inst(units, nunits, u, &op_u, &next_u, &oparg);
        _PyBcBranch br;
        if (classify_branch(units, nunits, op_u, next_u, opcode, oparg, &br)) {
            assert(bi < nbranches);
            facts->branches[bi++] = br;
        }
        _PyBcAnchor anc;
        if (classify_anchor(nunits, u, op_u, next_u, opcode, oparg, &anc)) {
            assert(ai < nanchors);
            facts->anchors[ai++] = anc;
        }
        u = next_u;
    }
    assert(bi == nbranches && ai == nanchors);

    if (nline_entries > 0) {
        uint32_t li = 0;
        PyCodeAddressRange bounds;
        _PyCode_InitAddressRange(code, &bounds);
        int last_line = -1;
        while (_PyLineTable_NextAddressRange(&bounds)) {
            if (bounds.ar_line != last_line && bounds.ar_line != -1) {
                assert(li < nline_entries);
                facts->line_starts[li++] = bounds.ar_line;
                last_line = bounds.ar_line;
            }
        }
        qsort(facts->line_starts, li, sizeof(int32_t), cmp_i32);
        uint32_t unique = 0;
        for (uint32_t k = 0; k < li; k++) {
            if (unique == 0 || facts->line_starts[k] != facts->line_starts[unique - 1]) {
                facts->line_starts[unique++] = facts->line_starts[k];
            }
        }
        facts->nlines = unique;
    }

    return facts;
}

/* ---- Static branch, jump, yield, and line queries ---- */

bool
_PyBc_NextBranch(PyCodeObject *code, int32_t *cursor_unit, _PyBcBranch *out)
{
    const _Py_CODEUNIT *units = _PyCode_CODE(code);
    int nunits = (int)Py_SIZE(code);
    int u = *cursor_unit;
    while (u < nunits) {
        int op_u, next_u;
        uint32_t oparg;
        int opcode = decode_inst(units, nunits, u, &op_u, &next_u, &oparg);
        if (classify_branch(units, nunits, op_u, next_u, opcode, oparg, out)) {
            *cursor_unit = (out->kind == _PY_BC_BRANCH_COND)
                ? out->left.unit : next_u;
            return true;
        }
        u = next_u;
    }
    *cursor_unit = u;
    return false;
}

static uint32_t
lower_bound_branch(const _PyBcFacts *facts, int32_t start_unit)
{
    uint32_t lo = 0, hi = facts->nbranches;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (facts->branches[mid].inst.unit < start_unit) {
            lo = mid + 1;
        }
        else {
            hi = mid;
        }
    }
    return lo;
}

static uint32_t
lower_bound_anchor_op(const _PyBcFacts *facts, int32_t unit)
{
    uint32_t lo = 0, hi = facts->nanchors;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (facts->anchors[mid].op.unit < unit) {
            lo = mid + 1;
        }
        else {
            hi = mid;
        }
    }
    return lo;
}

/* Look up an anchor matching `unit` whether the caller passed its first
 * EXTENDED_ARG unit (`start`) or its opcode unit (`op`). */
static const _PyBcAnchor *
find_anchor_at(const _PyBcFacts *facts, int32_t unit, uint8_t kind)
{
    uint32_t idx = lower_bound_anchor_op(facts, unit);
    if (idx < facts->nanchors) {
        const _PyBcAnchor *anc = &facts->anchors[idx];
        if (anc->start.unit <= unit && unit <= anc->op.unit &&
            anc->kind == kind)
        {
            return anc;
        }
    }
    return NULL;
}

/* Decode the bytecode instruction covering `target_u` (which may be either
 * a leading EXTENDED_ARG unit or the opcode unit) from unit 0 so inline CACHE
 * words can never be mistaken for EXTENDED_ARG prefixes. */
static bool
decode_inst_covering(const _Py_CODEUNIT *units, int nunits, int target_u,
                     int *start_u_out, int *op_u_out, int *next_u_out,
                     int *opcode_out, uint32_t *oparg_out)
{
    for (int u = 0; u < nunits; ) {
        int op_u, next_u;
        uint32_t oparg;
        int opcode = decode_inst(units, nunits, u, &op_u, &next_u, &oparg);
        if (target_u < u) {
            return false;
        }
        if (target_u <= op_u) {
            *start_u_out = u;
            *op_u_out = op_u;
            *next_u_out = next_u;
            *opcode_out = opcode;
            *oparg_out = oparg;
            return true;
        }
        u = next_u;
    }
    return false;
}

const _PyBcBranch *
_PyBc_FindBranchInSpan(const _PyBcFacts *facts, PyBcPC start, PyBcPC end)
{
    if (facts == NULL || !(_PyBc_IsValid(start)) || end.unit <= start.unit) {
        return NULL;
    }
    uint32_t idx = lower_bound_branch(facts, start.unit);
    if (idx < facts->nbranches && facts->branches[idx].inst.unit < end.unit) {
        return &facts->branches[idx];
    }
    return NULL;
}

const _PyBcBranch *
_PyBc_FindAsyncForInSpan(const _PyBcFacts *facts, PyBcPC start, PyBcPC end)
{
    if (facts == NULL || !(_PyBc_IsValid(start)) || end.unit <= start.unit) {
        return NULL;
    }
    for (uint32_t idx = lower_bound_branch(facts, start.unit);
         idx < facts->nbranches && facts->branches[idx].inst.unit < end.unit;
         idx++)
    {
        if (facts->branches[idx].kind == _PY_BC_BRANCH_ASYNC_FOR) {
            return &facts->branches[idx];
        }
    }
    return NULL;
}

bool
_PyBc_ResolveBranchInSpan(PyCodeObject *code, const _PyBcFacts *facts,
                          PyBcPC start, PyBcPC end,
                          bool is_send, bool is_end_async_for,
                          _PyBcBranch *out)
{
    int nunits = (int)Py_SIZE(code);
    if (!_PyBc_IsValid(start) || start.unit >= nunits) {
        return false;
    }
    int end_u = end.unit > nunits ? nunits : end.unit;
    if (end_u <= start.unit) {
        end_u = nunits;
    }
    PyBcPC clamped_end = {end_u};

    if (is_end_async_for) {
        const _PyBcBranch *br = _PyBc_FindAsyncForInSpan(facts, start, clamped_end);
        if (br != NULL) {
            *out = *br;
            return true;
        }
    }
    else if (!is_send) {
        const _PyBcBranch *br = _PyBc_FindBranchInSpan(facts, start, clamped_end);
        if (br != NULL) {
            *out = *br;
            return true;
        }
    }

    const _Py_CODEUNIT *units = _PyCode_CODE(code);
    int scan_u = start.unit;
    int cov_start, cov_op, cov_next, cov_opcode;
    uint32_t cov_oparg;
    if (decode_inst_covering(units, nunits, start.unit, &cov_start, &cov_op,
                             &cov_next, &cov_opcode, &cov_oparg))
    {
        scan_u = cov_start;
    }
    for (int u = scan_u; u < end_u; ) {
        int op_u, next_u;
        uint32_t oparg;
        int opcode = decode_inst(units, nunits, u, &op_u, &next_u, &oparg);
        if (is_send) {
            if (opcode == SEND) {
                int64_t end_send_u = (int64_t)next_u + (int64_t)oparg;
                if (end_send_u >= 0 && end_send_u < (int64_t)nunits &&
                    _PyOpcode_Deopt[units[end_send_u].op.code] == END_SEND)
                {
                    /* SEND's BRANCH_LEFT corresponds to upstream's
                     * INSTRUMENTED_NOT_TAKEN right after END_SEND, so its
                     * reported source is always END_SEND (not a preceding
                     * CLEANUP_THROW). */
                    int end_send_i = (int)end_send_u;
                    int left_u = end_send_i + 1;
                    uint8_t has_nt = 0;
                    if (left_u < nunits &&
                        _PyOpcode_Deopt[units[left_u].op.code] == NOT_TAKEN)
                    {
                        has_nt = 1;
                        left_u++;
                    }
                    *out = (_PyBcBranch){
                        .inst = {op_u},
                        .src = {end_send_i},
                        .left = {left_u},
                        .right = _PyBc_NO_PC,
                        .has_left = has_nt,
                        .kind = _PY_BC_BRANCH_ASYNC_FOR,
                    };
                    return true;
                }
                *out = (_PyBcBranch){
                    .inst = {op_u},
                    .src = {op_u},
                    .left = {next_u},
                    .right = _PyBc_NO_PC,
                    .has_left = 1,
                    .kind = _PY_BC_BRANCH_ASYNC_FOR,
                };
                return true;
            }
        }
        else if (is_end_async_for) {
            if (opcode == END_ASYNC_FOR &&
                classify_branch(units, nunits, op_u, next_u, opcode, oparg, out))
            {
                return true;
            }
        }
        else {
            if (classify_branch(units, nunits, op_u, next_u, opcode, oparg, out)) {
                return true;
            }
            if (opcode == POP_ITER && next_u <= nunits) {
                *out = (_PyBcBranch){
                    .inst = {op_u},
                    .src = {op_u},
                    .left = _PyBc_NO_PC,
                    .right = {next_u},
                    .has_left = 0,
                    .kind = _PY_BC_BRANCH_FOR_ITER,
                };
                return true;
            }
        }
        u = next_u;
    }
    return false;
}

bool
_PyBc_IsMonitoredJump(PyCodeObject *code, const _PyBcFacts *facts, PyBcPC start)
{
    int nunits = (int)Py_SIZE(code);
    if (!_PyBc_IsValid(start) || start.unit >= nunits) {
        return false;
    }
    if (facts != NULL) {
        return find_anchor_at(facts, start.unit, _PY_BC_ANCHOR_JUMP) != NULL;
    }
    const _Py_CODEUNIT *units = _PyCode_CODE(code);
    int start_u, op_u, next_u, opcode;
    uint32_t oparg;
    if (!decode_inst_covering(units, nunits, start.unit, &start_u, &op_u,
                              &next_u, &opcode, &oparg))
    {
        return false;
    }
    return opcode == JUMP_FORWARD || opcode == JUMP_BACKWARD;
}

PyBcPC
_PyBc_JumpDest(PyCodeObject *code, const _PyBcFacts *facts, PyBcPC start)
{
    int nunits = (int)Py_SIZE(code);
    if (!_PyBc_IsValid(start) || start.unit >= nunits) {
        return _PyBc_NO_PC;
    }
    if (facts != NULL) {
        const _PyBcAnchor *anc = find_anchor_at(facts, start.unit,
                                                _PY_BC_ANCHOR_JUMP);
        return anc != NULL ? anc->target : _PyBc_NO_PC;
    }
    const _Py_CODEUNIT *units = _PyCode_CODE(code);
    int start_u, op_u, next_u, opcode;
    uint32_t oparg;
    if (!decode_inst_covering(units, nunits, start.unit, &start_u, &op_u,
                              &next_u, &opcode, &oparg))
    {
        return _PyBc_NO_PC;
    }
    _PyBcAnchor anc;
    if (classify_anchor(nunits, start_u, op_u, next_u, opcode, oparg, &anc) &&
        anc.kind == _PY_BC_ANCHOR_JUMP)
    {
        return anc.target;
    }
    return _PyBc_NO_PC;
}

PyBcPC
_PyBc_FindYieldInSpan(PyCodeObject *code, const _PyBcFacts *facts,
                      PyBcPC start, PyBcPC end)
{
    int nunits = (int)Py_SIZE(code);
    if (!_PyBc_IsValid(start) || start.unit >= nunits) {
        return _PyBc_NO_PC;
    }
    int end_u = end.unit > nunits ? nunits : end.unit;
    if (end_u <= start.unit) {
        end_u = nunits;
    }
    if (facts != NULL) {
        for (uint32_t idx = lower_bound_anchor_op(facts, start.unit);
             idx < facts->nanchors && facts->anchors[idx].op.unit < end_u;
             idx++)
        {
            if (facts->anchors[idx].kind == _PY_BC_ANCHOR_YIELD_VALUE) {
                return facts->anchors[idx].op;
            }
        }
        return _PyBc_NO_PC;
    }
    const _Py_CODEUNIT *units = _PyCode_CODE(code);
    int scan_u = start.unit;
    int cov_start, cov_op, cov_next, cov_opcode;
    uint32_t cov_oparg;
    if (decode_inst_covering(units, nunits, start.unit, &cov_start, &cov_op,
                             &cov_next, &cov_opcode, &cov_oparg))
    {
        scan_u = cov_start;
    }
    for (int u = scan_u; u < end_u; ) {
        int op_u, next_u;
        uint32_t oparg;
        int opcode = decode_inst(units, nunits, u, &op_u, &next_u, &oparg);
        if (opcode == YIELD_VALUE) {
            return (PyBcPC){op_u};
        }
        u = next_u;
    }
    return _PyBc_NO_PC;
}

int
_PyBc_FirstLineAtOrAfter(PyCodeObject *code, const _PyBcFacts *facts, int lineno)
{
    if (facts != NULL) {
        uint32_t lo = 0, hi = facts->nlines;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (facts->line_starts[mid] < lineno) {
                lo = mid + 1;
            }
            else {
                hi = mid;
            }
        }
        return lo < facts->nlines ? (int)facts->line_starts[lo] : -1;
    }
    PyCodeAddressRange bounds;
    _PyCode_InitAddressRange(code, &bounds);
    int last_line = -1;
    int result = INT_MAX;
    while (_PyLineTable_NextAddressRange(&bounds)) {
        if (bounds.ar_line != last_line && bounds.ar_line != -1) {
            if (bounds.ar_line >= lineno && bounds.ar_line < result) {
                result = bounds.ar_line;
            }
            last_line = bounds.ar_line;
        }
    }
    return result == INT_MAX ? -1 : result;
}

/* ---- Pure bytecode f_lineno target selection ---- */

/* Model CPython's evaluation stack over co_code (matching upstream
 * Objects/frameobject.c) so multi-site lines (such as a `for` header vs its
 * `END_FOR` exit) select the exact target upstream chooses before register-IR
 * landing resolution and ownership planning. */
typedef enum {
    BC_STACK_ITERATOR = 1,
    BC_STACK_EXCEPT = 2,
    BC_STACK_OBJECT = 3,
    BC_STACK_NULL = 4,
    BC_STACK_LASTI = 5,
} BcStackKind;

#define BC_STACK_BITS 3
#define BC_STACK_MASK ((1LL << BC_STACK_BITS) - 1)
#define BC_STACK_UNINITIALIZED (-2LL)
#define BC_STACK_OVERFLOWED (-1LL)
#define BC_STACK_EMPTY 0LL
#define BC_STACK_MAX_ENTRIES (63 / BC_STACK_BITS)
#define BC_STACK_WILL_OVERFLOW (1ULL << ((BC_STACK_MAX_ENTRIES - 1) * BC_STACK_BITS))

static inline int64_t
bc_stack_push(int64_t stack, BcStackKind kind)
{
    if ((uint64_t)stack >= BC_STACK_WILL_OVERFLOW) {
        return BC_STACK_OVERFLOWED;
    }
    return (stack << BC_STACK_BITS) | kind;
}

static inline int64_t
bc_stack_pop(int64_t stack)
{
    return Py_ARITHMETIC_RIGHT_SHIFT(int64_t, stack, BC_STACK_BITS);
}

static inline BcStackKind
bc_stack_top(int64_t stack)
{
    return (BcStackKind)(stack & BC_STACK_MASK);
}

static inline BcStackKind
bc_stack_peek(int64_t stack, int n)
{
    assert(n >= 1);
    return (BcStackKind)((stack >> (BC_STACK_BITS * (n - 1))) & BC_STACK_MASK);
}

static int64_t
bc_stack_swap(int64_t stack, int n)
{
    assert(n >= 1);
    BcStackKind to_swap = bc_stack_peek(stack, n);
    BcStackKind top = bc_stack_top(stack);
    int shift = BC_STACK_BITS * (n - 1);
    int64_t replaced_low = (stack & ~(BC_STACK_MASK << shift)) |
                           ((int64_t)top << shift);
    return (replaced_low & ~BC_STACK_MASK) | to_swap;
}

static int64_t
bc_stack_pop_to_level(int64_t stack, int level)
{
    if (level == 0) {
        return BC_STACK_EMPTY;
    }
    int64_t level_max = BC_STACK_MASK << ((level - 1) * BC_STACK_BITS);
    while (stack > level_max) {
        stack = bc_stack_pop(stack);
    }
    return stack;
}

static int
bc_stack_compatible_kind(BcStackKind from, BcStackKind to)
{
    if (to == 0) {
        return 0;
    }
    if (to == BC_STACK_OBJECT) {
        return from != BC_STACK_NULL;
    }
    if (to == BC_STACK_NULL) {
        return 1;
    }
    return from == to;
}

static int
bc_stack_compatible(int64_t from_stack, int64_t to_stack)
{
    if (from_stack < 0 || to_stack < 0) {
        return 0;
    }
    while (from_stack > to_stack) {
        from_stack = bc_stack_pop(from_stack);
    }
    while (from_stack) {
        if (!bc_stack_compatible_kind(bc_stack_top(from_stack),
                                      bc_stack_top(to_stack)))
        {
            return 0;
        }
        from_stack = bc_stack_pop(from_stack);
        to_stack = bc_stack_pop(to_stack);
    }
    return to_stack == 0;
}

_PyBcJumpTarget
_PyBc_SelectJumpTarget(PyCodeObject *code, PyBcPC anchor, bool anchor_exact,
                       int new_lineno, _PyBc_SameSpanFn same_span,
                       void *same_span_ctx)
{
    _PyBcJumpTarget res = {
        .analyzed = false,
        .accepted = false,
        .stack_too_deep = false,
        .error = false,
        .best = _PyBc_NO_PC,
        .landing = _PyBc_NO_PC,
    };
    int bc_len = (int)Py_SIZE(code);
    int bc_cur = anchor.unit;
    if (bc_len <= 0 || bc_cur < 0 || bc_cur >= bc_len) {
        return res;
    }
    int *bc_lines = PyMem_New(int, bc_len);
    int64_t *stacks = PyMem_New(int64_t, bc_len + 1);
    int *prev_inst = PyMem_New(int, bc_len);
    unsigned char *is_target = PyMem_Calloc((size_t)bc_len, 1);
    if (bc_lines == NULL || stacks == NULL || prev_inst == NULL || is_target == NULL) {
        PyMem_Free(bc_lines);
        PyMem_Free(stacks);
        PyMem_Free(prev_inst);
        PyMem_Free(is_target);
        PyErr_NoMemory();
        res.error = true;
        return res;
    }
    for (int i = 0; i < bc_len; i++) {
        bc_lines[i] = -1;
        prev_inst[i] = -1;
    }
    PyCodeAddressRange bounds;
    _PyCode_InitAddressRange(code, &bounds);
    int last_line = -1;
    while (_PyLineTable_NextAddressRange(&bounds)) {
        int start_u = bounds.ar_start / (int)sizeof(_Py_CODEUNIT);
        if (start_u < bc_len && bounds.ar_line != last_line && bounds.ar_line != -1) {
            bc_lines[start_u] = bounds.ar_line;
            last_line = bounds.ar_line;
        }
    }
    const _Py_CODEUNIT *units = _PyCode_CODE(code);
    bool valid = true;
    int last_inst = -1;
    for (int i = 0; i < bc_len; ) {
        int inst_start = i;
        prev_inst[inst_start] = last_inst;
        last_inst = inst_start;
        int op_u, next_i;
        uint32_t oparg;
        int opcode = decode_inst(units, bc_len, i, &op_u, &next_i, &oparg);
        if (next_i > bc_len) {
            valid = false;
            break;
        }
        switch (opcode) {
            case POP_JUMP_IF_FALSE:
            case POP_JUMP_IF_TRUE:
            case POP_JUMP_IF_NONE:
            case POP_JUMP_IF_NOT_NONE:
            case SEND:
            case JUMP_FORWARD:
            case FOR_ITER: {
                int64_t j = (int64_t)next_i + (int64_t)oparg;
                if (j >= 0 && j < (int64_t)bc_len) {
                    is_target[j] = 1;
                }
                break;
            }
            case JUMP_BACKWARD:
            case JUMP_BACKWARD_NO_INTERRUPT: {
                int64_t j = (int64_t)next_i - (int64_t)oparg;
                if (j >= 0 && j < (int64_t)bc_len) {
                    is_target[j] = 1;
                }
                break;
            }
            default:
                break;
        }
        i = next_i;
    }
    for (int i = 1; i <= bc_len; i++) {
        stacks[i] = BC_STACK_UNINITIALIZED;
    }
    stacks[0] = BC_STACK_EMPTY;
    int todo = 1;
    while (todo && valid) {
        todo = 0;
        for (int i = 0; i < bc_len && valid; ) {
            int64_t next_stack = stacks[i];
            _Py_CODEUNIT inst = units[i];
            int opcode = _PyOpcode_Deopt[inst.op.code];
            uint32_t oparg = 0;
            while (opcode == EXTENDED_ARG && i + 1 < bc_len) {
                oparg = (oparg << 8) | inst.op.arg;
                i++;
                inst = units[i];
                opcode = _PyOpcode_Deopt[inst.op.code];
                stacks[i] = next_stack;
            }
            oparg = (oparg << 8) | inst.op.arg;
            int next_i = i + _PyOpcode_Caches[opcode] + 1;
            if (next_i > bc_len) {
                valid = false;
                break;
            }
            if (next_stack == BC_STACK_UNINITIALIZED) {
                i = next_i;
                continue;
            }
            switch (opcode) {
                case POP_JUMP_IF_FALSE:
                case POP_JUMP_IF_TRUE:
                case POP_JUMP_IF_NONE:
                case POP_JUMP_IF_NOT_NONE: {
                    int64_t j = (int64_t)next_i + (int64_t)oparg;
                    if (j < 0 || j >= (int64_t)bc_len) {
                        valid = false;
                        break;
                    }
                    next_stack = bc_stack_pop(next_stack);
                    stacks[j] = next_stack;
                    stacks[next_i] = next_stack;
                    break;
                }
                case SEND: {
                    int64_t j = (int64_t)next_i + (int64_t)oparg;
                    if (j < 0 || j >= (int64_t)bc_len) {
                        valid = false;
                        break;
                    }
                    stacks[j] = next_stack;
                    stacks[next_i] = next_stack;
                    break;
                }
                case JUMP_FORWARD: {
                    int64_t j = (int64_t)next_i + (int64_t)oparg;
                    if (j < 0 || j >= (int64_t)bc_len) {
                        valid = false;
                        break;
                    }
                    stacks[j] = next_stack;
                    break;
                }
                case JUMP_BACKWARD:
                case JUMP_BACKWARD_NO_INTERRUPT: {
                    int64_t j = (int64_t)next_i - (int64_t)oparg;
                    if (j < 0 || j >= (int64_t)bc_len) {
                        valid = false;
                        break;
                    }
                    if (stacks[j] == BC_STACK_UNINITIALIZED && j < i) {
                        todo = 1;
                    }
                    stacks[j] = next_stack;
                    break;
                }
                case GET_ITER:
                    next_stack = bc_stack_push(bc_stack_pop(next_stack), BC_STACK_ITERATOR);
                    next_stack = bc_stack_push(next_stack, BC_STACK_ITERATOR);
                    stacks[next_i] = next_stack;
                    break;
                case GET_AITER:
                    next_stack = bc_stack_push(bc_stack_pop(next_stack), BC_STACK_ITERATOR);
                    stacks[next_i] = next_stack;
                    break;
                case FOR_ITER: {
                    int64_t target_stack = bc_stack_push(next_stack, BC_STACK_OBJECT);
                    int64_t j = (int64_t)next_i + (int64_t)oparg;
                    if (j < 0 || j >= (int64_t)bc_len) {
                        valid = false;
                        break;
                    }
                    stacks[next_i] = target_stack;
                    stacks[j] = target_stack;
                    break;
                }
                case END_ASYNC_FOR:
                    next_stack = bc_stack_pop(bc_stack_pop(next_stack));
                    stacks[next_i] = next_stack;
                    break;
                case PUSH_EXC_INFO:
                    next_stack = bc_stack_push(next_stack, BC_STACK_EXCEPT);
                    stacks[next_i] = next_stack;
                    break;
                case POP_EXCEPT:
                    next_stack = bc_stack_pop(next_stack);
                    stacks[next_i] = next_stack;
                    break;
                case RETURN_VALUE:
                case RAISE_VARARGS:
                case RERAISE:
                    break;
                case PUSH_NULL:
                    next_stack = bc_stack_push(next_stack, BC_STACK_NULL);
                    stacks[next_i] = next_stack;
                    break;
                case LOAD_GLOBAL:
                    next_stack = bc_stack_push(next_stack, BC_STACK_OBJECT);
                    if (oparg & 1) {
                        next_stack = bc_stack_push(next_stack, BC_STACK_NULL);
                    }
                    stacks[next_i] = next_stack;
                    break;
                case LOAD_ATTR:
                    if (oparg & 1) {
                        next_stack = bc_stack_pop(next_stack);
                        next_stack = bc_stack_push(next_stack, BC_STACK_OBJECT);
                        next_stack = bc_stack_push(next_stack, BC_STACK_NULL);
                    }
                    stacks[next_i] = next_stack;
                    break;
                case SWAP:
                    if (oparg < 1 || oparg > (uint32_t)BC_STACK_MAX_ENTRIES) {
                        next_stack = BC_STACK_OVERFLOWED;
                    }
                    else {
                        next_stack = bc_stack_swap(next_stack, (int)oparg);
                    }
                    stacks[next_i] = next_stack;
                    break;
                case COPY:
                    if (oparg < 1 || oparg > (uint32_t)BC_STACK_MAX_ENTRIES) {
                        next_stack = BC_STACK_OVERFLOWED;
                    }
                    else {
                        next_stack = bc_stack_push(next_stack, bc_stack_peek(next_stack, (int)oparg));
                    }
                    stacks[next_i] = next_stack;
                    break;
                default: {
                    if (oparg > (uint32_t)INT_MAX) {
                        valid = false;
                        break;
                    }
                    int delta = PyCompile_OpcodeStackEffect(opcode, (int)oparg);
                    if (delta == PY_INVALID_STACK_EFFECT) {
                        valid = false;
                        break;
                    }
                    while (delta < 0) {
                        next_stack = bc_stack_pop(next_stack);
                        delta++;
                    }
                    while (delta > 0) {
                        next_stack = bc_stack_push(next_stack, BC_STACK_OBJECT);
                        delta--;
                    }
                    stacks[next_i] = next_stack;
                    break;
                }
            }
            i = next_i;
        }
        unsigned char *scan = (unsigned char *)PyBytes_AS_STRING(code->co_exceptiontable);
        unsigned char *end = scan + PyBytes_GET_SIZE(code->co_exceptiontable);
        while (valid && scan < end) {
            int start_offset, size, handler, depth_and_lasti;
            scan = parse_varint(scan, &start_offset);
            scan = parse_varint(scan, &size);
            scan = parse_varint(scan, &handler);
            scan = parse_varint(scan, &depth_and_lasti);
            if (start_offset < 0 || start_offset >= bc_len ||
                handler < 0 || handler >= bc_len)
            {
                valid = false;
                break;
            }
            is_target[handler] = 1;
            int level = depth_and_lasti >> 1;
            int lasti = depth_and_lasti & 1;
            if (stacks[start_offset] != BC_STACK_UNINITIALIZED &&
                stacks[handler] == BC_STACK_UNINITIALIZED)
            {
                todo = 1;
                int64_t target_stack = bc_stack_pop_to_level(stacks[start_offset], level);
                if (lasti) {
                    target_stack = bc_stack_push(target_stack, BC_STACK_LASTI);
                }
                target_stack = bc_stack_push(target_stack, BC_STACK_EXCEPT);
                stacks[handler] = target_stack;
            }
        }
    }
    if (!anchor_exact && same_span != NULL) {
        while (bc_cur > 0 && bc_lines[bc_cur] < 0 && !is_target[bc_cur]) {
            int prev = prev_inst[bc_cur];
            if (prev < 0 || !same_span(code, (PyBcPC){prev}, same_span_ctx)) {
                break;
            }
            bc_cur = prev;
        }
    }
    if (valid && stacks[bc_cur] >= 0) {
        res.analyzed = true;
        int64_t best_stack = BC_STACK_OVERFLOWED;
        int bc_best = -1;
        int64_t start_stack = stacks[bc_cur];
        for (int i = 0; i < bc_len; i++) {
            if (bc_lines[i] == new_lineno &&
                bc_stack_compatible(start_stack, stacks[i]) &&
                stacks[i] > best_stack)
            {
                best_stack = stacks[i];
                bc_best = i;
            }
        }
        if (bc_best >= 0) {
            res.accepted = true;
            res.best = (PyBcPC){bc_best};
            int bc_target = bc_best;
            if (_PyOpcode_Deopt[units[bc_target].op.code] == END_FOR) {
                bc_target++;
                if (bc_target < bc_len &&
                    _PyOpcode_Deopt[units[bc_target].op.code] == POP_ITER)
                {
                    bc_target++;
                }
            }
            if (bc_target < bc_len) {
                res.landing = (PyBcPC){bc_target};
            }
        }
    }
    else if (valid && stacks[bc_cur] == BC_STACK_OVERFLOWED) {
        for (int i = 0; i < bc_len; i++) {
            if (bc_lines[i] == new_lineno) {
                res.stack_too_deep = true;
                break;
            }
        }
    }
    PyMem_Free(bc_lines);
    PyMem_Free(stacks);
    PyMem_Free(prev_inst);
    PyMem_Free(is_target);
    return res;
}

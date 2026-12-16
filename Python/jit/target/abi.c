/* The trace backend's ABI classifier (Include/internal/pycore_jit_target.h;
 * pyjit/design/externs-and-call-backend.md 3): where each argument and
 * result of a C call travels, from the callee's signature (_PyTraceCSig,
 * which the generator writes into the op table) and a convention's tables
 * (_PyTraceAbi).
 *
 * The rules are SysV x86-64's, the only C convention the backend has:
 * integers and pointers take the next integer argument register, doubles the
 * next floating-point one, and either goes to the next 8-byte slot of the
 * outgoing area when its class has none left.  A struct of at most two
 * eightbytes travels in registers, each eightbyte by its class, when both
 * classes have the registers it needs; otherwise, and for a larger struct,
 * its words take consecutive slots.  A result of one or two parts comes back
 * in the result registers of their classes; a larger one is written through
 * a pointer that the caller passes as the first integer argument.
 *
 * This file also holds the test externs: C functions of the call shapes
 * that Lib/test/test_trace_abi.py compiles kernels against. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_target.h"

#ifdef _PY_JIT_SUPPORTED

/* A register of class cls for one more part, or -1 */
static int
take_reg(const _PyTraceAbi *abi, int cls, uint8_t *next)
{
    if (next[cls] == abi->nargs[cls]) {
        return -1;
    }
    return abi->args[cls][next[cls]++];
}

static int
scalar_class(const _PyTraceCScalar *s)
{
    return s->kind == _PyTRACE_C_F64 ? _PyTRACE_FPR : _PyTRACE_GPR;
}

static int
add_part(_PyTraceCallLayout *out, _PyTraceCPart part)
{
    if (out->nparts == _PyTRACE_MAX_C_PARTS) {
        return -1;
    }
    out->args[out->nparts++] = part;
    return 0;
}

static _PyJitLoc
slot_loc(uint32_t slot)
{
    return (_PyJitLoc){_PyJIT_LOC_ARG, 0, (uint16_t)slot};
}

static int
add_stack_agg(_PyTraceCallLayout *out, uint32_t *slots, int a, int words)
{
    if (add_part(out, (_PyTraceCPart){slot_loc(*slots), _PyTRACE_GPR, 8, 0,
                                      (uint8_t)a, 0, (uint8_t)words, 0}) < 0) {
        return -1;
    }
    *slots += (uint32_t)words;
    return 0;
}

static int
classify_agg_aapcs64(const _PyTraceAbi *abi, const _PyTraceCScalar *s, int a,
                     int words, uint8_t *next, uint32_t *slots,
                     _PyTraceCallLayout *out)
{
    int is_hfa = (words >= 1 && words <= 4 &&
                  s->f64_words == ((1u << words) - 1u));
    if (is_hfa || words <= 2) {
        int cls = is_hfa ? _PyTRACE_FPR : _PyTRACE_GPR;
        if (next[cls] + words <= abi->nargs[cls]) {
            for (int w = 0; w < words; w++) {
                int reg = take_reg(abi, cls, next);
                if (add_part(out, (_PyTraceCPart){_PyJitLoc_Reg(cls, reg),
                                                  (uint8_t)cls, 8, 0,
                                                  (uint8_t)a, (uint8_t)w,
                                                  1, 0}) < 0) {
                    return -1;
                }
            }
            return 0;
        }
        next[cls] = abi->nargs[cls];
        return add_stack_agg(out, slots, a, words);
    }
    if (abi->agg_large_by_ref) {
        int reg = take_reg(abi, _PyTRACE_GPR, next);
        _PyJitLoc at = reg >= 0 ? _PyJitLoc_Reg(_PyTRACE_GPR, reg)
                                : slot_loc((*slots)++);
        return add_part(out, (_PyTraceCPart){at, _PyTRACE_GPR, 8, 0,
                                             (uint8_t)a, 0, (uint8_t)words, 1});
    }
    return add_stack_agg(out, slots, a, words);
}

static int
classify_agg_sysv(const _PyTraceAbi *abi, const _PyTraceCScalar *s, int a,
                  int words, uint8_t *next, uint32_t *slots,
                  _PyTraceCallLayout *out)
{
    int need[_PyTRACE_NCLASSES] = {0};
    for (int w = 0; w < words; w++) {
        need[(s->f64_words >> w & 1) ? _PyTRACE_FPR : _PyTRACE_GPR]++;
    }
    if (words <= 2 &&
        next[_PyTRACE_GPR] + need[_PyTRACE_GPR] <= abi->nargs[_PyTRACE_GPR] &&
        next[_PyTRACE_FPR] + need[_PyTRACE_FPR] <= abi->nargs[_PyTRACE_FPR])
    {
        for (int w = 0; w < words; w++) {
            int cls = (s->f64_words >> w & 1) ? _PyTRACE_FPR : _PyTRACE_GPR;
            int reg = take_reg(abi, cls, next);
            if (add_part(out, (_PyTraceCPart){_PyJitLoc_Reg(cls, reg),
                                              (uint8_t)cls, 8, 0,
                                              (uint8_t)a, (uint8_t)w,
                                              1, 0}) < 0) {
                return -1;
            }
        }
        return 0;
    }
    return add_stack_agg(out, slots, a, words);
}

int
_PyTraceAbi_Classify(const _PyTraceAbi *abi, const _PyTraceCSig *sig, _PyTraceCallLayout *out)
{
    memset(out, 0, sizeof(*out));
    if (sig->nargs > _PyTRACE_MAX_C_ARGS || sig->nresult > 3) {
        return -1;
    }
    uint8_t next[_PyTRACE_NCLASSES] = {0};
    uint32_t slots = 0;
    /* The result */
    out->nresult = sig->nresult;
    int result_all_f64 = sig->nresult > 0;
    for (int i = 0; i < sig->nresult; i++) {
        if (sig->result[i].kind == _PyTRACE_C_AGG) {
            return -1;
        }
        if (sig->result[i].kind != _PyTRACE_C_F64) {
            result_all_f64 = 0;
        }
    }
    if (sig->nresult == 3) {
        if (abi->agg_hfa_only && result_all_f64) {
            return -1;
        }
        out->result_in_memory = 1;
        if (abi->sret_consumes_arg && take_reg(abi, _PyTRACE_GPR, next) < 0) {
            return -1;
        }
    }
    uint8_t next_result[_PyTRACE_NCLASSES] = {0};
    int force_gpr_result = (abi->agg_hfa_only && sig->nresult == 2 && !result_all_f64);
    for (int i = 0; i < sig->nresult; i++) {
        const _PyTraceCScalar *s = &sig->result[i];
        int cls = force_gpr_result ? _PyTRACE_GPR : scalar_class(s);
        _PyTraceCPart *p = &out->result[i];
        *p = (_PyTraceCPart){{_PyJIT_LOC_NONE, 0, 0}, (uint8_t)cls, s->width,
                             s->is_signed, 0, (uint8_t)i, 1, 0};
        if (!out->result_in_memory) {
            if (next_result[cls] == 2) {
                return -1;
            }
            p->at = _PyJitLoc_Reg(cls, abi->results[cls][next_result[cls]++]);
        }
    }
    /* The arguments, in order */
    for (int a = 0; a < sig->nargs; a++) {
        const _PyTraceCScalar *s = &sig->args[a];
        if (s->kind != _PyTRACE_C_AGG) {
            int cls = scalar_class(s);
            int reg = take_reg(abi, cls, next);
            _PyJitLoc at = reg >= 0 ? _PyJitLoc_Reg(cls, reg) : slot_loc(slots++);
            if (add_part(out, (_PyTraceCPart){at, (uint8_t)cls, s->width, s->is_signed,
                                              (uint8_t)a, 0, 1, 0}) < 0) {
                return -1;
            }
            continue;
        }
        if (s->size == 0) {
            return -1;
        }
        int words = (s->size + 7) / 8;
        int rc = abi->agg_hfa_only
            ? classify_agg_aapcs64(abi, s, a, words, next, &slots, out)
            : classify_agg_sysv(abi, s, a, words, next, &slots, out);
        if (rc < 0) {
            return -1;
        }
    }
    out->nslots = (uint16_t)slots;
    out->stack_bytes = (uint16_t)_Py_SIZE_ROUND_UP(8 * slots, abi->stack_align);
    return 0;
}

/* ---- Test externs ------------------------------------------------------ */

/* Each weighs its arguments by position, so an argument in the wrong place
 * changes the result */

int64_t
_PyTraceTest_Args7(int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5,
                   int64_t a6)
{
    return a0 + 2 * a1 + 3 * a2 + 4 * a3 + 5 * a4 + 6 * a5 + 7 * a6;
}

int64_t
_PyTraceTest_Args8(int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5,
                   int64_t a6, int64_t a7)
{
    return _PyTraceTest_Args7(a0, a1, a2, a3, a4, a5, a6) + 8 * a7;
}

double
_PyTraceTest_Mixed(int64_t a0, double x, int64_t a1, int64_t a2, int64_t a3, int64_t a4,
                   int64_t a5, int64_t a6)
{
    return x * 0.5 + (double)_PyTraceTest_Args7(a0, a1, a2, a3, a4, a5, a6);
}

int64_t
_PyTraceTest_Structs(_PyTraceTestPair p, _PyTraceTestQuad q, int64_t a0, int64_t a1,
                     int64_t a2, int64_t a3, int64_t a4, int64_t a5)
{
    return p.i + (int64_t)(p.x * 4.0) + 3 * q.w[0] + 5 * q.w[1] + 7 * q.w[2] + 11 * q.w[3]
           + 13 * _PyTraceTest_Args7(a0, a1, a2, a3, a4, a5, 0);
}

int64_t
_PyTraceTest_Dishonest(int64_t a)
{
    if (a != 0) {
        Py_XDECREF(PyList_New(0));
    }
    return a;
}

#endif  /* _PY_JIT_SUPPORTED */

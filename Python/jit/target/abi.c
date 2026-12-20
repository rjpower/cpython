/*
 * Target-neutral C-call ABI layout classifier (_PyJitAbi_Classify) driven by
 * per-architecture _PyJitAbi register and aggregate-passing tables. Maps a
 * _PyTraceCSig into register and stack-slot _PyTraceCPart descriptors for
 * target/backend.c call emission and test extern kernels.
 *
 * Implements SysV AMD64 and AAPCS64 scalar, aggregate, and sret packing
 * deterministically without mutating target state. Target register tables and
 * call emission live in backends/<arch>/trace.c and target/backend.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_target.h"

#ifdef _PY_JIT_SUPPORTED

/* ABI classification rules for both supported C calling conventions:
 *
 * SysV AMD64:
 *   - Integer/pointer scalars take RDI..R9 and double scalars take XMM0..XMM7,
 *     spilling to consecutive 8-byte outgoing stack slots once a class is full.
 *   - Aggregates up to two eightbytes travel in GPR/FPR registers per eightbyte
 *     when both classes have enough free registers; larger aggregates or those
 *     lacking registers pass consecutively on the stack.
 *   - Results up to two parts return in RAX/RDX and XMM0/XMM1; 3-word results
 *     return via an sret pointer passed as a hidden first GPR argument (RDI).
 *
 * AAPCS64:
 *   - Integer/pointer scalars take X0..X7 and double scalars take D0..D7,
 *     spilling to 8-byte outgoing stack slots once a class is full.
 *   - Homogeneous Floating-point Aggregates (HFAs, 1..4 doubles) travel in
 *     consecutive D registers, and non-HFA aggregates <= 16 bytes travel in
 *     consecutive X registers; if a class lacks registers, that class is
 *     exhausted and the aggregate passes on the stack. Non-HFA aggregates
 *     > 16 bytes pass by pointer (staged in outgoing slots, pointer in GPR or
 *     outgoing slot).
 *   - Results up to two scalars or 1..2-double HFAs return in X0/X1 or D0/D1
 *     (mixed 2-word non-HFA results return in X0/X1); larger in-memory
 *     results return via the dedicated sret register X8 without consuming X0.
 */

/* A register of class cls for one more part, or -1 */
static int
take_reg(const _PyJitAbi *abi, int cls, uint8_t *next)
{
    if (next[cls] == abi->nargs[cls]) {
        return -1;
    }
    return abi->args[cls][next[cls]++];
}

static int
scalar_class(const _PyTraceCScalar *s)
{
    return s->kind == _PyTRACE_C_F64 ? _PyJIT_FPR : _PyJIT_GPR;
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
    if (add_part(out, (_PyTraceCPart){slot_loc(*slots), _PyJIT_GPR, 8, 0,
                                      (uint8_t)a, 0, (uint8_t)words, 0}) < 0) {
        return -1;
    }
    *slots += (uint32_t)words;
    return 0;
}

static int
classify_agg_aapcs64(const _PyJitAbi *abi, const _PyTraceCScalar *s, int a,
                     int words, uint8_t *next, uint32_t *slots,
                     _PyTraceCallLayout *out)
{
    int is_hfa = (words >= 1 && words <= 4 &&
                  s->f64_words == ((1u << words) - 1u));
    if (is_hfa || words <= 2) {
        int cls = is_hfa ? _PyJIT_FPR : _PyJIT_GPR;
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
        int reg = take_reg(abi, _PyJIT_GPR, next);
        _PyJitLoc at = reg >= 0 ? _PyJitLoc_Reg(_PyJIT_GPR, reg)
                                : slot_loc((*slots)++);
        return add_part(out, (_PyTraceCPart){at, _PyJIT_GPR, 8, 0,
                                             (uint8_t)a, 0, (uint8_t)words, 1});
    }
    return add_stack_agg(out, slots, a, words);
}

static int
classify_agg_sysv(const _PyJitAbi *abi, const _PyTraceCScalar *s, int a,
                  int words, uint8_t *next, uint32_t *slots,
                  _PyTraceCallLayout *out)
{
    int need[_PyJIT_NCLASSES] = {0};
    for (int w = 0; w < words; w++) {
        need[(s->f64_words >> w & 1) ? _PyJIT_FPR : _PyJIT_GPR]++;
    }
    if (words <= 2 &&
        next[_PyJIT_GPR] + need[_PyJIT_GPR] <= abi->nargs[_PyJIT_GPR] &&
        next[_PyJIT_FPR] + need[_PyJIT_FPR] <= abi->nargs[_PyJIT_FPR])
    {
        for (int w = 0; w < words; w++) {
            int cls = (s->f64_words >> w & 1) ? _PyJIT_FPR : _PyJIT_GPR;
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
_PyJitAbi_Classify(const _PyJitAbi *abi, const _PyTraceCSig *sig, _PyTraceCallLayout *out)
{
    memset(out, 0, sizeof(*out));
    if (sig->nargs > _PyTRACE_MAX_C_ARGS || sig->nresult > 3) {
        return -1;
    }
    uint8_t next[_PyJIT_NCLASSES] = {0};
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
        if (abi->sret_consumes_arg && take_reg(abi, _PyJIT_GPR, next) < 0) {
            return -1;
        }
    }
    uint8_t next_result[_PyJIT_NCLASSES] = {0};
    int force_gpr_result = (abi->agg_hfa_only && sig->nresult == 2 && !result_all_f64);
    for (int i = 0; i < sig->nresult; i++) {
        const _PyTraceCScalar *s = &sig->result[i];
        int cls = force_gpr_result ? _PyJIT_GPR : scalar_class(s);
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
            if (reg < 0 && abi->pack_small_stack_args && s->width < 8) {
                /* Darwin AAPCS64 packs narrow (<8B) stack arguments tightly
                 * rather than promoting them to 8-byte slots; reject them
                 * explicitly until packed stack-slot offsets are supported. */
                return -1;
            }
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

/* ---- Test externs ---- */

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

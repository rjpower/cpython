/*
 * Private concrete layouts of MJPassCtx and MJAnalysisCache shared
 * exclusively by the Method-JIT pass driver (Python/jit/method/passes/pass.c)
 * and dominator analysis builder (Python/jit/method/passes/dom.c).
 *
 * Optimization passes see MJPassCtx and MJAnalysisCache as incomplete opaque
 * types through opt.h / internal.h and request epoch-stamped analyses via
 * _PyMethodAn_Dom(), _PyMethodAn_DomIfValid(), and _PyMethodAn_CandScan().
 */

#ifndef Py_JIT_METHOD_PASS_IMPL_H
#define Py_JIT_METHOD_PASS_IMPL_H

#ifndef PYJIT_ALLOW_METHOD_PASS_IMPL
#  error "method/pass_impl.h is private to method/passes/{pass,dom}.c"
#endif

#include "opt.h"

#ifdef _PY_JIT_SUPPORTED

/* ---- Private epoch-checked dominator and known-zero analysis cache ---- */

#define MJ_AN_KNOWN_ZERO (1u << 4)

struct MJAnalysisCache {
    MJDomTree dt;
    uint32_t  dom_epoch;
    int       dom_flags;
    uint8_t   dom_valid;
    uint8_t   dom_has_idom;
    uint8_t   dom_declined;
    int       dom_declined_flags;
#if !defined(NDEBUG) || defined(Py_DEBUG)
    uint64_t  dom_cfg_fp;
#endif
    /* Epoch-stamped known-zero temp-slot forward must-analysis. */
    uint64_t (*kz_in)[2];
    uint32_t  kz_nb;
    uint32_t  kz_epoch;
    int32_t   kz_w0_entry;
    int       kz_nfixed;
    int       kz_nslots;
    uint8_t   kz_valid;
};

/* ---- Private optimization pass context ---- */

struct MJPassCtx {
    MJMethod   *m;
    uint16_t    valid_an;
    int         any_changed;
    MJCandScan  cand_scan;
    uint8_t     cand_scan_valid;
    uint32_t    cand_scan_epoch;
};

/* ---- Private manager helpers shared between pass.c and dom.c ---- */

extern int _PyMethodAn_DomEnsure(MJMethod *m, uint16_t need,
                                 uint16_t *valid_an_io,
                                 const MJDomTree **out_dt);
extern void _PyMethodAn_InvalidateDomSummaries(MJMethod *m);
extern void _PyMethodCfg_BumpEpoch(MJMethod *m);

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_PASS_IMPL_H */

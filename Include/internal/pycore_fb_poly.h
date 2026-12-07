#ifndef Py_INTERNAL_FB_POLY_H
#define Py_INTERNAL_FB_POLY_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_feedback.h"        // _PyFbHeader, _PyFbPoly, FB_POLY_SIZE
#include "pycore_rop_metadata.h"    // ROP_HANDLER_GetAttr_Poly*, ROP_HANDLER_GetMethod_Poly*
#include "pycore_structs.h"         // _PyIRWord

/* Shared polymorphic attribute/method feedback snapshot & validation API
 * (implemented in Python/specialize.c).
 *
 * Used by the specializer (specialize.c, specialize_attr.c), the Method JIT
 * inliner (method_inline.c), and the Trace JIT (trace_expand_spans.c) so all
 * tiers validate and snapshot fb.PolyShape / fb.PolyInstance / fb.PolyMethod
 * tables identically. */

typedef enum {
    _PyFB_POLY_NONE = 0,
    _PyFB_POLY_SHAPE,
    _PyFB_POLY_INSTANCE,
    _PyFB_POLY_METHOD,
} _PyFbPolyKind;

/* Flags controlling _PyFbPoly_Snapshot() validation and filtering. */
enum {
    /* Strict nomination mode: reject any malformed/incompatible row instead of
     * skipping it, and require at least 2 accepted rows. */
    _PyFB_POLY_SNAP_STRICT        = 1u << 0,
    /* Retain only rows whose type_version is currently live (or matches
     * keep_version). */
    _PyFB_POLY_SNAP_LIVE_ONLY     = 1u << 1,
    /* Reject duplicate type_version entries even for _PyFB_POLY_INSTANCE
     * (by default INSTANCE coalesces duplicate type_version rows that share
     * the same slot offset). */
    _PyFB_POLY_SNAP_DISTINCT_TV   = 1u << 2,
    /* Validate payload invariants required by JIT codegen: inline-values byte
     * offset >= offsetof(PyDictValues, values) for SHAPE/INSTANCE, and
     * non-zero class_value for METHOD. */
    _PyFB_POLY_SNAP_CHECK_PAYLOAD = 1u << 3,
    /* Compute common_basicsize across live row types when rows use inline
     * values layout. */
    _PyFB_POLY_SNAP_BASIS_SIZE    = 1u << 4,
};

typedef struct {
    _PyFbPolyKind kind;
    int count;
    /* METHOD: 1 if all rows are MethodValues, 0 if all NoDict, -1 if mixed.
     * SHAPE / INSTANCE: 1. */
    int all_values_layout;
    /* > 0 if all live rows share a positive tp_basicsize, else 0. */
    Py_ssize_t common_basicsize;
    uint32_t type_version[FB_POLY_SIZE];
    uint32_t aux[FB_POLY_SIZE];             // SHAPE: expected shape index; else 0
    uint32_t offset[FB_POLY_SIZE];          // SHAPE/INSTANCE: inline-values byte offset; else 0
    uint8_t values_layout[FB_POLY_SIZE];    // 1 if inline-values layout, else 0
    uint64_t class_value[FB_POLY_SIZE];     // METHOD: guarded class_value word bits; else 0
} _PyFbPolySnap;

/* Map a GetAttr/GetMethod polymorphic handler arm to its _PyFbPolyKind. */
static inline _PyFbPolyKind
_PyFbPoly_KindOfArm(int arm)
{
    switch (arm) {
        case ROP_HANDLER_GetAttr_PolyShape:
        case ROP_HANDLER_GetAttr_PolyShape_TL:
#ifdef Py_SHAPES
            return _PyFB_POLY_SHAPE;
#else
            return _PyFB_POLY_NONE;
#endif
        case ROP_HANDLER_GetAttr_PolyInstance:
        case ROP_HANDLER_GetAttr_PolyInstance_TL:
            return _PyFB_POLY_INSTANCE;
        case ROP_HANDLER_GetMethod_PolyMethod:
        case ROP_HANDLER_GetMethod_PolyMethod_TTL:
            return _PyFB_POLY_METHOD;
        default:
            return _PyFB_POLY_NONE;
    }
}

/* Validate and snapshot a _PyFbPoly table into *out.
 * Returns 1 if the snapshot satisfies the requested kind and flags, else 0.
 * Accepted rows always have nonzero, strictly distinct type_version entries. */
PyAPI_FUNC(int) _PyFbPoly_Snapshot(const _PyFbPoly *poly,
                                   const _PyFbHeader *h,
                                   _PyFbPolyKind kind,
                                   unsigned flags,
                                   uint32_t keep_version,
                                   _PyFbPolySnap *out);

/* Convenience wrapper: resolve _PyFbPoly from an executing copy's word buffer
 * and feedback entry header, then call _PyFbPoly_Snapshot(). */
PyAPI_FUNC(int) _PyFbPoly_SnapshotFromWords(const _PyIRWord *words,
                                            const _PyFbHeader *h,
                                            _PyFbPolyKind kind,
                                            unsigned flags,
                                            _PyFbPolySnap *out);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_FB_POLY_H */

/* Core specialization feedback lattice, counters, stats, and
 * binary/subscript/truth classifiers (see specialize_attr.c and
 * specialize_call.c for attribute/global and call specialization). */

#include "specialize_internal.h"


/* Polymorphic feedback.
 *
 * An entry describes the newest specialisation of its site.  When a
 * specialised site is about to be re-specialised, _PySpec_FbBegin() saves the
 * observation that the entry still describes in a poly table, and
 * specialize() then adds the new observation, up to FB_POLY_SIZE of them;
 * one more makes the site megamorphic.  _PySpec_FbBegin() also clears the entry
 * body, so the fields of a row are the ones its handler reads, plus the
 * operand versions recorded by fb_begin_unary() and friends, and zero
 * otherwise.  Poly tables belong to the feedback block of the current
 * frame's bytecode, since the specialiser always runs on behalf of that
 * frame. */

typedef struct {
    uint32_t type_version;
    uint32_t aux;
    uint32_t index;
    _PyFbPayload payload;
} fb_row;

_PyFbBlock *
_PySpec_FbBlock(_PyInstr *instr)
{
    _PyCodeExec *exec = _PyFrame_Exec(current_frame());
    assert(exec->words <= instr && instr < exec->words + exec->nwords);
    return _PyIR_FbBlock(exec->words);
}

static fb_row
fb_row_of(_PyFbHeader *h, int opcode)
{
    fb_row row = {0};
    switch (h->kind) {
        case FB_UNARY:
            row.type_version = ((_PyFbUnary *)h)->type_version;
            break;
        case FB_BINARY:
            row.type_version = ((_PyFbBinary *)h)->lhs_version;
            row.aux = ((_PyFbBinary *)h)->rhs_version;
            row.payload.descr = ((_PyFbBinary *)h)->descr;
            break;
        case FB_ATTR:
            row.type_version = ((_PyFbAttr *)h)->type_version;
            row.aux = ((_PyFbAttr *)h)->dict_version;
            row.index = ((_PyFbAttr *)h)->index;
            /* A historical observation copies metadata, never a live borrow.
             * The recorded handler identifies the active payload member. */
            switch (opcode) {
                case ROP_HANDLER_GetAttr_Shape:
                    row.payload.read_kind = ((_PyFbAttr *)h)->read_kind;
                    break;
                case ROP_HANDLER_GetAttr_GetSet:
                case ROP_HANDLER_GetMethod_MethodValues:
                case ROP_HANDLER_GetMethod_NoDict:
                case ROP_HANDLER_GetMethod_LazyDict:
                case ROP_HANDLER_GetMethod_ClassMethod:
                case ROP_HANDLER_GetAttr_Class:
                case ROP_HANDLER_GetAttr_NonDescriptorValues:
                case ROP_HANDLER_GetAttr_NonDescriptorNoDict:
                    row.payload.class_value = ((_PyFbAttr *)h)->class_value;
                    break;
                default:
                    break;
            }
            break;
        case FB_CALL:
            row.type_version = ((_PyFbCall *)h)->func_version;
            row.aux = ((_PyFbCall *)h)->callable_type_version;
            if (opcode == ROP_HANDLER_Call_Exact ||
                opcode == ROP_HANDLER_Call_BoundExact)
            {
                row.payload.callee = ((_PyFbCall *)h)->callee;
            }
            break;
        default:
            Py_UNREACHABLE();
    }
    return row;
}

static void
fb_put_row(_PyFbPoly *poly, int i, fb_row row, int opcode)
{
    poly->type_version[i] = row.type_version;
    poly->aux[i] = row.aux;
    poly->index[i] = row.index;
    poly->payload[i] = row.payload;
    poly->handler[i] = (uint16_t)opcode;
}

/* Allocate a fresh zeroed _PyFbPoly table for site H in its feedback block.
 * Returns NULL when allocation is forbidden or fails. */
_PyFbPoly *
_PySpec_FbPolyAlloc(_PyInstr *instr, _PyFbHeader *h, bool may_allocate)
{
    _PyFbBlock *block = _PySpec_FbBlock(instr);
    uint32_t n = block->npoly;
    if ((n & (n - 1)) == 0) {
        if (!may_allocate) {
            return NULL;
        }
        size_t capacity = n ? 2 * (size_t)n : 1;
        _PyFbPoly *poly = _PyMem_NoScanRealloc(block->poly, capacity * sizeof(_PyFbPoly));
        if (poly == NULL) {
            return NULL;
        }
        block->poly = poly;
    }
    memset(&block->poly[n], 0, sizeof(_PyFbPoly));
    block->npoly = n + 1;
    h->poly = (n + 1) * sizeof(_PyFbPoly);
    return &block->poly[n];
}

/* Return whether a recorded type version is still live (or matches keep_version). */
bool
_PySpec_FbTypeVersionLive(uint32_t ver, uint32_t keep_version)
{
    if (ver == 0 || ver == keep_version) {
        return true;
    }
#ifndef Py_GIL_DISABLED
    return _PyType_LookupByVersion(ver) != NULL;
#else
    return true;
#endif
}

/* Compact out rows whose type_version is no longer live (e.g. a class whose
 * tp_version_tag was bumped after ht_cached_keys grew), zeroing tail slots.
 * Returns the remaining live row count. */
int
_PySpec_FbPolyPruneDeadTypes(_PyFbPoly *poly, uint32_t keep_version)
{
    int dst = 0;
    for (int i = 0; i < FB_POLY_SIZE && poly->handler[i] != 0; i++) {
        if (!_PySpec_FbTypeVersionLive(poly->type_version[i], keep_version)) {
            continue;
        }
        if (dst != i) {
            poly->type_version[dst] = poly->type_version[i];
            poly->aux[dst] = poly->aux[i];
            poly->index[dst] = poly->index[i];
            poly->payload[dst] = poly->payload[i];
            poly->handler[dst] = poly->handler[i];
        }
        dst++;
    }
    for (int i = dst; i < FB_POLY_SIZE; i++) {
        poly->type_version[i] = 0;
        poly->aux[i] = 0;
        poly->index[i] = 0;
        poly->payload[i] = (_PyFbPayload){0};
        poly->handler[i] = 0;
    }
    return dst;
}

/* Save the observation of a specialised MONO site in a new poly table.
 * Losing it to a failed allocation only loses feedback. */
static void
fb_save_mono(_PyInstr *instr, _PyFbHeader *h, int opcode, bool may_allocate)
{
    _PyFbPoly *poly = _PySpec_FbPolyAlloc(instr, h, may_allocate);
    if (poly == NULL) {
        return;
    }
    fb_put_row(poly, 0, fb_row_of(h, opcode), opcode);
}

/* Called by each specialiser of a site that keeps poly rows, before it
 * rewrites the entry.  Every specialiser then replaces the opcode in memory,
 * through specialize(), unspecialize() or LOAD_ATTR's retry of an absent
 * attribute, so no specialised handler reads the cleared entry. */
static _PyFbHeader *
fb_begin_ex(_PyInstr *instr, bool may_allocate)
{
    _PyFbHeader *h = instr_fb(instr);
    assert(h != NULL);
    // Entry 0 is a header and never specialises
    assert(!is_shared_entry(h));
    if (h->state == FB_MONO && h->poly == 0 && instr_is_specialized(instr)) {
        // The feedback names the declared arm, not its slot-class member
        fb_save_mono(instr, h, _PyIR_DeclaredArm(IR_HANDLER(*instr)), may_allocate);
    }
    // Constant sizes, so that the compiler inlines the stores.
    // Preserve monotonically accumulated container_shape bits on unary/binary
    // sites so polymorphic key/width transitions remain visible to the JIT.
    switch (h->kind) {
        case FB_UNARY: {
            uint32_t prev_shape = ((_PyFbUnary *)h)->container_shape;
            memset(h + 1, 0, sizeof(_PyFbUnary) - sizeof(_PyFbHeader));
            if (prev_shape & _Py_FB_CSHAPE_VALID) {
                ((_PyFbUnary *)h)->container_shape = prev_shape;
            }
            break;
        }
        case FB_BINARY: {
            uint32_t prev_shape = ((_PyFbBinary *)h)->container_shape;
            memset(h + 1, 0, sizeof(_PyFbBinary) - sizeof(_PyFbHeader));
            if (prev_shape & _Py_FB_CSHAPE_VALID) {
                ((_PyFbBinary *)h)->container_shape = prev_shape;
            }
            break;
        }
        case FB_ATTR:
            memset(h + 1, 0, sizeof(_PyFbAttr) - sizeof(_PyFbHeader));
            break;
        case FB_CALL:
            memset(h + 1, 0, _PyFbCall_SPECIALISED_SIZE);
            break;
        default:
            Py_UNREACHABLE();
    }
    return h;
}

_PyFbHeader *
_PySpec_FbBegin(_PyInstr *instr)
{
    return fb_begin_ex(instr, true);
}

/* Inline values

   An operand may be an inline int or float (see pycore_value.h). The
   specializer tests it through its value, with PyValue_TYPE() and the
   inline-aware int checks, and fails where an int or float cannot be the
   operand, such as the owner of LOAD_ATTR, whose specialized forms guard on
   an object's type. Binary nomination uses canonical type/compact predicates
   and only inspects object operands where those types require them. */



/* Record the new specialisation OPCODE of a site in its poly table. */
void
_PySpec_FbRecord(_PyInstr *instr, _PyFbHeader *h, int opcode)
{
    if (h->poly == 0) {
        h->state = FB_MONO;
        return;
    }
    if (h->state == FB_MEGA) {
        return;
    }
    _PyFbPoly *poly = _PyFb_PolyOf(_PySpec_FbBlock(instr), h);
    fb_row row = fb_row_of(h, opcode);
    int i = 0;
    while (i < FB_POLY_SIZE && poly->handler[i] != 0 &&
           (poly->type_version[i] != row.type_version ||
            poly->aux[i] != row.aux || poly->handler[i] != opcode)) {
        i++;
    }
    if (i == FB_POLY_SIZE) {
        h->state = FB_MEGA;
        return;
    }
    fb_put_row(poly, i, row, opcode);
    h->state = poly->handler[1] != 0 ? FB_POLY : FB_MONO;
}

int
_PyFbPoly_Snapshot(const _PyFbPoly *poly, const _PyFbHeader *h,
                   _PyFbPolyKind kind, unsigned flags,
                   uint32_t keep_version, _PyFbPolySnap *out)
{
    *out = (_PyFbPolySnap){
        .kind = kind,
        .all_values_layout = -1,
    };
    if (poly == NULL || h == NULL || h->state != FB_POLY || h->poly == 0) {
        return 0;
    }
#ifndef Py_SHAPES
    if (kind == _PyFB_POLY_SHAPE) {
        return 0;
    }
#endif
    int strict = (flags & _PyFB_POLY_SNAP_STRICT) != 0;
    int live_only = (flags & _PyFB_POLY_SNAP_LIVE_ONLY) != 0;
    int distinct_tv = (flags & _PyFB_POLY_SNAP_DISTINCT_TV) != 0;
    int check_payload = (flags & _PyFB_POLY_SNAP_CHECK_PAYLOAD) != 0;
    int want_bsize = (flags & _PyFB_POLY_SNAP_BASIS_SIZE) != 0;
    Py_ssize_t common_bsize = -1;

    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t op = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        if (op == 0) {
            break;
        }
        uint32_t tv = poly->type_version[i];
        uint32_t aux = 0;
        uint32_t offset = 0;
        uint8_t vl = 1;
        uint64_t cval = 0;

        int row_ok = (tv != 0);
        switch (kind) {
            case _PyFB_POLY_SHAPE:
#ifdef Py_SHAPES
                if (strict && op != ROP_HANDLER_GetAttr_Shape) {
                    row_ok = 0;
                }
                if (poly->payload[i].read_kind != _Py_FB_READ_SHAPE ||
                    poly->aux[i] == _Py_SHAPE_NONE) {
                    row_ok = 0;
                }
                if (check_payload &&
                    poly->index[i] < offsetof(PyDictValues, values)) {
                    row_ok = 0;
                }
                aux = poly->aux[i];
                offset = poly->index[i];
                vl = 1;
#else
                row_ok = 0;
#endif
                break;
            case _PyFB_POLY_INSTANCE:
                if (op != ROP_HANDLER_GetAttr_Shape &&
                    op != ROP_HANDLER_GetAttr_Instance) {
                    row_ok = 0;
                }
                if (check_payload &&
                    poly->index[i] < offsetof(PyDictValues, values)) {
                    row_ok = 0;
                }
                offset = poly->index[i];
                vl = 1;
                break;
            case _PyFB_POLY_METHOD:
                if (op == ROP_HANDLER_GetMethod_MethodValues ||
                    op == ROP_HANDLER_GetMethod_MethodValues_TTL) {
                    vl = 1;
                }
                else if (op == ROP_HANDLER_GetMethod_NoDict ||
                         op == ROP_HANDLER_GetMethod_NoDict_TTL) {
                    vl = 0;
                }
                else {
                    row_ok = 0;
                }
                cval = _PyValue_Word(_PyValueGuarded_Load(poly->payload[i].class_value));
                if (check_payload && cval == 0) {
                    return 0;
                }
                break;
            default:
                return 0;
        }
        if (!row_ok) {
            if (strict) {
                return 0;
            }
            continue;
        }

        if (live_only && !_PySpec_FbTypeVersionLive(tv, keep_version)) {
            continue;
        }

        /* Keep type_version entries strictly unique so branchless JIT probes
         * remain one-hot. For INSTANCE, two shapes of the same type at the
         * same inline-values offset coalesce into one entry; conflicting
         * offsets for the same type fail. */
        int dup_idx = -1;
        for (int j = 0; j < out->count; j++) {
            if (out->type_version[j] == tv) {
                dup_idx = j;
                break;
            }
        }
        if (dup_idx >= 0) {
            if (kind == _PyFB_POLY_INSTANCE && !distinct_tv &&
                out->offset[dup_idx] == offset) {
                continue;
            }
            return 0;
        }

        int r = out->count++;
        out->type_version[r] = tv;
        out->aux[r] = aux;
        out->offset[r] = offset;
        out->values_layout[r] = vl;
        out->class_value[r] = cval;

        if (kind == _PyFB_POLY_METHOD) {
            if (r == 0) {
                out->all_values_layout = vl;
            }
            else if (out->all_values_layout != (int)vl) {
                out->all_values_layout = -1;
            }
        }
        else {
            out->all_values_layout = 1;
        }

        if (want_bsize && common_bsize != 0 &&
            (kind != _PyFB_POLY_METHOD || out->all_values_layout == 1))
        {
            PyTypeObject *row_tp = _PyType_LookupByVersion(tv);
            if (row_tp == NULL || row_tp->tp_basicsize <= 0) {
                common_bsize = 0;
            }
            else if (common_bsize < 0) {
                common_bsize = row_tp->tp_basicsize;
            }
            else if (common_bsize != row_tp->tp_basicsize) {
                common_bsize = 0;
            }
        }
    }

    out->common_basicsize = common_bsize > 0 ? common_bsize : 0;
    return strict ? (out->count >= 2) : (out->count > 0);
}

int
_PyFbPoly_SnapshotFromWords(const _PyIRWord *words, const _PyFbHeader *h,
                            _PyFbPolyKind kind, unsigned flags,
                            _PyFbPolySnap *out)
{
    if (words == NULL || h == NULL || h->poly == 0) {
        *out = (_PyFbPolySnap){.kind = kind, .all_values_layout = -1};
        return 0;
    }
    _PyFbBlock *fb_block = _PyIR_FbBlock((_PyIRWord *)words);
    if (fb_block == NULL || fb_block->poly == NULL) {
        *out = (_PyFbPolySnap){.kind = kind, .all_values_layout = -1};
        return 0;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(fb_block, h);
    return _PyFbPoly_Snapshot(poly, h, kind, flags, 0, out);
}

/* Nomination has already proved each offset against its exact type/name and
 * filled shape. Execution still checks the current type version and shape. */
int
_PySpec_FbShapeReadSet(_PyInstr *instr, _PyFbHeader *h)
{
#ifdef Py_SHAPES
    if (h->state != FB_POLY || h->poly == 0) {
        return 0;
    }
    _PyFbPoly *poly = _PyFb_PolyOf(_PySpec_FbBlock(instr), h);
    (void)_PySpec_FbPolyPruneDeadTypes(poly, 0);
    _PyFbPolySnap snap;
    return _PyFbPoly_Snapshot(poly, h, _PyFB_POLY_SHAPE,
                              _PyFB_POLY_SNAP_STRICT | _PyFB_POLY_SNAP_DISTINCT_TV,
                              0, &snap);
#else
    (void)instr;
    (void)h;
    return 0;
#endif
}

/* Nomination of GetMethod.PolyMethod: the site has recorded two or more
 * receiver types, and every row (written by _PySpec_FbRecord() through
 * fb_put_row(), as the shape rows are) is a method observation with a
 * distinct type version. */
int
_PySpec_FbMethodPolySet(_PyInstr *instr, _PyFbHeader *h)
{
    if (h->state != FB_POLY || h->poly == 0) {
        return 0;
    }
    _PyFbPoly *poly = _PyFb_PolyOf(_PySpec_FbBlock(instr), h);
    (void)_PySpec_FbPolyPruneDeadTypes(poly, 0);
    _PyFbPolySnap snap;
    return _PyFbPoly_Snapshot(poly, h, _PyFB_POLY_METHOD,
                              _PyFB_POLY_SNAP_STRICT | _PyFB_POLY_SNAP_DISTINCT_TV,
                              0, &snap);
}

/* Feedback only moves toward generic (V8's monomorphic, polymorphic,
 * megamorphic lattice): a specialisation that would give a word back the
 * specialised arm it held before its current one installs the code's
 * generic arm instead, for good.  The site has flipped between arms (a
 * tuple and a list, a float and an int): re-specialising it again would
 * only flip it again, and every flip diverts its compiled copies and
 * recompiles the code (Python/jit.c).  The entry goes megamorphic and its
 * counter unreachable, so the generic arm never samples again.  The arm
 * that a specialised word leaves for another specialised arm is kept in
 * the entry's prior; one that leaves for the generic arm (unspecialize())
 * is not, so a site that deoptimises and settles again specialises again.
 * Returns the arm to install. */
int
_PySpec_TowardGeneric(_PyInstr *instr, _PyFbHeader *h, int handler)
{
    int current = _PyIR_DeclaredArm(IR_HANDLER(FT_ATOMIC_LOAD_UINT64_RELAXED(*instr)));
    _PyInterpreterFrame *frame = current_frame();
    int generic = _PyIR_DeclaredArm(_PyCode_InstrHandler(
        _PyFrame_GetCode(frame), _PyFrame_InstrOffset(frame, instr)));
    int declared = _PyIR_DeclaredArm(handler);
    if (h->state == FB_MEGA) {
        set_counter(h, initial_unreachable_backoff_counter());
        return generic;
    }
    if (h->kind == FB_ATTR && h->state == FB_POLY &&
        (declared == ROP_HANDLER_GetAttr_Hint ||
         declared == ROP_HANDLER_GetAttr_PointerSlot))
    {
        return generic;
    }
    if (declared == current || declared == generic) {
        return handler;
    }
    if (declared == h->prior) {
        h->state = FB_MEGA;
        set_counter(h, initial_unreachable_backoff_counter());
        return generic;
    }
    if (current != generic) {
        h->prior = (uint16_t)current;
    }
    return handler;
}

/* The adaptation rows of the register instruction families
 * (Python/register_ops/lib/; pycore_rop_rows.h). */

void
_PyRop_Backoff(_PyFbHeader *h)
{
    assert(!is_shared_entry(h));
    _Py_BackoffCounter c = load_counter(h);
    if (backoff_counter_is_unreachable(c)) {
        return;
    }
    set_counter(h, adaptive_counter_backoff(c));
}

static int binary_op_extended_specialization(PyObject *lhs, PyObject *rhs, int oparg,
                                             _PyBinaryOpSpecializationDescr **descr);

bool
_PyRop_FindExtension(_PyFbBinary *fb, uint32_t op, PyValueBorrow lhs_st, PyValueBorrow rhs_st)
{
    if (!PyValue_IsObject(lhs_st) || !PyValue_IsObject(rhs_st)) {
        return false;
    }
    _PyBinaryOpSpecializationDescr *descr;
    if (!binary_op_extended_specialization(PyValue_AsKnownObjectBorrow(lhs_st),
                                           PyValue_AsKnownObjectBorrow(rhs_st),
                                           op, &descr)) {
        return false;
    }
    fb->descr = descr;
    return true;
}

static inline uint32_t
fb_type_version_refresh(PyTypeObject *tp)
{
    uint32_t v = fb_type_version(tp);
#ifndef Py_GIL_DISABLED
    if (v >= _Py_TYPE_VERSION_NEXT) {
        _PyType_CacheVersionTag(&_PyInterpreterState_GET()->types, tp, v);
    }
#endif
    return v;
}

void
_PyRop_RecordOperands(_PyFbBinary *fb, PyValueBorrow a, PyValueBorrow b)
{
    if (is_shared_entry(&fb->h)) {
        return;
    }
    uint32_t prev_shape = (fb->container_shape & _Py_FB_CSHAPE_VALID)
        ? fb->container_shape : 0;
    memset(&fb->h + 1, 0, sizeof(_PyFbBinary) - sizeof(_PyFbHeader));
    if (prev_shape != 0) {
        fb->container_shape = prev_shape;
    }
    fb->lhs_version = fb_type_version_refresh(PyValue_TYPE(a));
    fb->rhs_version = fb_type_version_refresh(PyValue_TYPE(b));
}

static uint32_t
fb_classify_container_key(PyValueBorrow k)
{
    if (PyValue_IsNull(k)) {
        return 0;
    }
    if (PyValue_IsInlineInt(k)) {
        return (PyValue_InlineInt64(k) != -1)
            ? _Py_FB_CSHAPE_KEY_INT51
            : _Py_FB_CSHAPE_KEY_OTHER;
    }
    if (PyValue_IsObject(k)) {
        PyObject *ko = PyValue_AsKnownObjectBorrow(k);
        if (PyUnicode_CheckExact(ko)) {
            return _Py_FB_CSHAPE_KEY_STR;
        }
        if (Py_TYPE(ko)->tp_hash == PyObject_GenericHash) {
            return _Py_FB_CSHAPE_KEY_PTR;
        }
    }
    return _Py_FB_CSHAPE_KEY_OTHER;
}

static uint32_t
fb_classify_dict_table(PyObject *obj)
{
    if (obj == NULL || !PyDict_Check(obj)) {
        return 0;
    }
#ifdef Py_GIL_DISABLED
    return 0;
#else
    PyDictObject *mp = (PyDictObject *)obj;
    if (mp->ma_values != NULL) {
        return _Py_FB_CSHAPE_DK_SPLIT;
    }
    PyDictKeysObject *dk = mp->ma_keys;
    if (dk == NULL) {
        return 0;
    }
    uint32_t bits = (dk->dk_kind == DICT_KEYS_UNICODE)
        ? _Py_FB_CSHAPE_DK_UNICODE
        : _Py_FB_CSHAPE_DK_GENERAL;
    uint8_t log2 = dk->dk_log2_size;
    if (log2 <= 7) {
        bits |= _Py_FB_CSHAPE_IDX_U8;
    }
    else if (log2 <= 15) {
        bits |= _Py_FB_CSHAPE_IDX_U16;
    }
    else {
        bits |= _Py_FB_CSHAPE_IDX_U32;
    }
    return bits;
#endif
}

static inline bool
fb_frame_slot_read(_PyInterpreterFrame *frame, int slot, PyValueBorrow *out)
{
    int limit = _PyFrame_NumSlots(frame);
    if (slot < 0 || slot >= limit) {
        return false;
    }
    *out = PyValue_Borrow(_PyFrame_Slots(frame)[slot]);
    return true;
}

/* Record cheap key-kind, dict index-width, and dict-keys layout shape bits
 * into existing feedback storage when a container-specialized arm is installed
 * via _PyRop_Install(). */
static void
fb_record_container_shape(_PyInstr *instr, _PyFbHeader *h, int handler)
{
    _PyInterpreterFrame *frame = current_frame();
    if (frame == NULL) {
        return;
    }
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*instr);
    int arm = _PyIR_DeclaredArm(handler);

    if (h->kind == FB_CONTAINS &&
        (arm == ROP_HANDLER_Contains_Dict || arm == ROP_HANDLER_Contains_Set))
    {
        PyValueBorrow item, container;
        if (!fb_frame_slot_read(frame, (int)IR_B(word), &item) ||
            !fb_frame_slot_read(frame, (int)IR_C(word), &container))
        {
            return;
        }
        uint32_t bits = fb_classify_container_key(item);
        if (arm == ROP_HANDLER_Contains_Dict && PyValue_IsObject(container)) {
            bits |= fb_classify_dict_table(PyValue_AsKnownObjectBorrow(container));
        }
        if (bits != 0) {
            ((_PyFbContains *)h)->container_shape |= bits | _Py_FB_CSHAPE_VALID;
        }
        return;
    }

    if (h->kind == FB_COMPARE &&
        (arm == ROP_HANDLER_TestBranch_Set_CONTAINS ||
         arm == ROP_HANDLER_TestBranch_Dict_CONTAINS))
    {
        PyValueBorrow item, container;
        if (!fb_frame_slot_read(frame, (int)IR_A(word), &item) ||
            !fb_frame_slot_read(frame, (int)IR_B(word), &container))
        {
            return;
        }
        uint32_t bits = fb_classify_container_key(item);
        if (arm == ROP_HANDLER_TestBranch_Dict_CONTAINS &&
            PyValue_IsObject(container))
        {
            bits |= fb_classify_dict_table(PyValue_AsKnownObjectBorrow(container));
        }
        if (bits != 0) {
            ((_PyFbCompare *)h)->container_shape |= bits | _Py_FB_CSHAPE_VALID;
        }
        return;
    }

    if (h->kind == FB_UNARY &&
        (arm == ROP_HANDLER_IterOpen_Dict ||
         arm == ROP_HANDLER_IterOpen_DictItems ||
         arm == ROP_HANDLER_IterOpen_DictValues ||
         arm == ROP_HANDLER_ForIter_Dict ||
         arm == ROP_HANDLER_ForIter_DictItems ||
         arm == ROP_HANDLER_ForIter_DictValues ||
         arm == ROP_HANDLER_ForIter_DictItemIter ||
         arm == ROP_HANDLER_ForIter_Slot))
    {
        PyValueBorrow recv;
        if (!fb_frame_slot_read(frame, (int)IR_B(word), &recv) ||
            !PyValue_IsObject(recv))
        {
            return;
        }
        PyObject *obj = PyValue_AsKnownObjectBorrow(recv);
        PyObject *dict_obj = NULL;
        if (PyDict_Check(obj)) {
            dict_obj = obj;
        }
        else if (PyDictKeys_Check(obj) || PyDictItems_Check(obj) ||
                 PyDictValues_Check(obj))
        {
            dict_obj = (PyObject *)((_PyDictViewObject *)obj)->dv_dict;
        }
        else if (Py_IS_TYPE(obj, &PyDictIterKey_Type) ||
                 Py_IS_TYPE(obj, &PyDictIterValue_Type) ||
                 Py_IS_TYPE(obj, &PyDictIterItem_Type))
        {
            dict_obj = (PyObject *)((_PyDictIterObject *)obj)->di_dict;
        }
        uint32_t bits = fb_classify_dict_table(dict_obj);
        if (bits != 0) {
            ((_PyFbUnary *)h)->container_shape |= bits | _Py_FB_CSHAPE_VALID;
        }
        return;
    }

    if (h->kind == FB_CALL &&
        (arm == ROP_HANDLER_Call_DescriptorFast ||
         arm == ROP_HANDLER_Call_DescriptorFastKeywords ||
         arm == ROP_HANDLER_Call_BuiltinFast ||
         arm == ROP_HANDLER_Call_BuiltinFastKeywords))
    {
        int total_ops = (int)IR_C(word);
        int self_slot = (word & IR_F_NO_SELF) == 0;
        int first_arg = 0;
        if (self_slot && total_ops > 0) {
            PyValueBorrow s0;
            if (fb_frame_slot_read(frame, _PyIR_CallOperand(instr, 0), &s0) &&
                PyValue_IsNull(s0))
            {
                first_arg = 1;
            }
        }
        PyObject *recv_obj = NULL;
        PyValueBorrow key_val = {0};
        if (arm == ROP_HANDLER_Call_DescriptorFast ||
            arm == ROP_HANDLER_Call_DescriptorFastKeywords)
        {
            PyValueBorrow rv;
            if (first_arg + 1 >= total_ops ||
                !fb_frame_slot_read(frame,
                                    _PyIR_CallOperand(instr, first_arg), &rv) ||
                !PyValue_IsObject(rv) ||
                !fb_frame_slot_read(frame,
                                    _PyIR_CallOperand(instr, first_arg + 1),
                                    &key_val))
            {
                return;
            }
            recv_obj = PyValue_AsKnownObjectBorrow(rv);
        }
        else {
            PyValueBorrow fn_val;
            if (first_arg >= total_ops ||
                !fb_frame_slot_read(frame, (int)IR_B(word), &fn_val) ||
                !PyValue_IsObject(fn_val) ||
                !fb_frame_slot_read(frame,
                                    _PyIR_CallOperand(instr, first_arg),
                                    &key_val))
            {
                return;
            }
            PyObject *fn = PyValue_AsKnownObjectBorrow(fn_val);
            if (!PyCFunction_CheckExact(fn)) {
                return;
            }
            PyValueBorrow self_val = PyValue_Borrow(((PyCFunctionObject *)fn)->m_self);
            if (!PyValue_IsObject(self_val)) {
                return;
            }
            recv_obj = PyValue_AsKnownObjectBorrow(self_val);
        }
        if (recv_obj == NULL) {
            return;
        }
        uint32_t bits = 0;
        if (PySet_CheckExact(recv_obj) || PyFrozenSet_CheckExact(recv_obj)) {
            bits = fb_classify_container_key(key_val);
        }
        else if (PyDict_Check(recv_obj)) {
            bits = fb_classify_container_key(key_val) |
                   fb_classify_dict_table(recv_obj);
        }
        if (bits != 0) {
            _PyFbCall *cfb = (_PyFbCall *)h;
            if (cfb->func_version == 0 ||
                (cfb->container_shape & _Py_FB_CSHAPE_VALID) != 0)
            {
                cfb->container_shape |= bits | _Py_FB_CSHAPE_VALID;
            }
        }
    }
}

static void
fb_attr_clear_cached_recipe(_PyFbAttr *fb)
{
    /* Clear cached recipe fields after type_version so GetAttr.Generic
     * cannot claim a stale Property or GetattributeOverridden frame after
     * de-specializing to generic, while preserving fb->type_version for
     * feedback observers such as _testinternalcapi.get_feedback(). */
    fb->func_version = 0;
    fb->offset = 0;
    fb->read_kind = 0;
    fb->descr = NULL;
    fb->class_value = (_PyValueGuarded){0};
}

int
_PyRop_Install(_PyInstr *instr, _PyFbHeader *h, int handler)
{
    if (is_shared_entry(h)) {
        return -1;
    }
    if (!_PyRop_ArmAdmits(handler, FT_ATOMIC_LOAD_UINT64_RELAXED(*instr))) {
        /* The word's lists do not have the lengths the candidate's signature
         * declares: the site backs off, as for a refused classification */
        set_counter(h, adaptive_counter_backoff(load_counter(h)));
        return -1;
    }
    _PyInterpreterFrame *frame = current_frame();
    int generic = _PyIR_DeclaredArm(_PyCode_InstrHandler(
        _PyFrame_GetCode(frame), _PyFrame_InstrOffset(frame, instr)));
    if (_PyIR_DeclaredArm(handler) == generic) {
        /* Explicit unspecialize back to generic: advance exponential backoff
         * (without resetting to cooldown), consume the current call's tick to
         * match upstream DISPATCH_SAME_OPARG() after unspecialize(instr),
         * clear any stale FB_ATTR recipe once generic is installed, and return
         * 0 ("same") so GetAttr.Generic runs directly. */
        _Py_BackoffCounter cur = load_counter(h);
        if (!backoff_counter_is_unreachable(cur)) {
            set_counter(h, advance_backoff_counter(adaptive_counter_backoff(cur)));
        }
        _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*instr);
        if (IR_HANDLER(word) != _PyIR_LocalsArm(generic, word)) {
            if (!set_opcode(instr, generic)) {
                return -1;
            }
            if (h->kind == FB_ATTR) {
                fb_attr_clear_cached_recipe((_PyFbAttr *)h);
            }
        }
        return 0;
    }
    /* A nomination that does not change the word still consumes the
     * attempt, so the site does not sample again at once */
    set_counter(h, adaptive_counter_cooldown());
    int to = _PySpec_TowardGeneric(instr, h, handler);
    if (to == handler) {
        fb_record_container_shape(instr, h, handler);
    }
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*instr);
    if (IR_HANDLER(word) == _PyIR_LocalsArm(to, word)) {
        return 0;
    }
    /* Record the observation BEFORE set_opcode() so that a forward
     * FB_MONO -> FB_POLY transition updates h->state before set_opcode()
     * notifies _PyJit_MarkWordChanged(..., h->state >= FB_POLY).
     * Poly arms read already-recorded rows; FB_ATTR observations were already
     * recorded once in attr_classify(). */
    if (to == handler) {
        assert(handler >= ROP_FIRST_HANDLER &&
               handler < ROP_FIRST_HANDLER + ROP_NUM_ARMS);
        if (!_PyRop_Arms[handler - ROP_FIRST_HANDLER].poly &&
            h->kind != FB_ATTR) {
            _PySpec_FbRecord(instr, h, handler);
        }
    }
    if (!set_opcode(instr, to)) {
        return -1;
    }
    if (to == generic && h->kind == FB_ATTR) {
        fb_attr_clear_cached_recipe((_PyFbAttr *)h);
    }
    return 1;
}

FunctionSignature
_PySpec_FunctionSignature(PyCodeObject *code)
{
    int flags = code->co_flags;
    if ((flags & (CO_VARKEYWORDS | CO_VARARGS)) || code->co_kwonlyargcount) {
        return GENERAL_SIGNATURE;
    }
    if ((flags & CO_OPTIMIZED) == 0) {
        return UNOPTIMIZED_SIGNATURE;
    }
    return SIMPLE_SIGNATURE;
}

/* A call of a generator function creates its object: no frame runs, so no
 * specialization may push one. */
bool
_PySpec_CodeCreatesGenerator(PyCodeObject *code)
{
    return (code->co_flags &
            (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0;
}

/* An optional specialization may fail without failing the current operation.
 * Cache nomination still requires a positive execution-image readiness proof. */
bool
_PySpec_PrepareFunctionExec(PyCodeObject *code)
{
    _PyCodeExec *exec = _PyCode_GetExec(code);
    if (exec == NULL) {
        PyErr_Clear();
        return false;
    }
    if ((exec->jit_lower_flags & (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED)) ==
        _PyEXEC_F_FAST_LOWERED)
    {
        PyInterpreterState *interp = _PyInterpreterState_GET();
        if (interp != NULL &&
            (interp->imports.find_and_load.import_level == 0 ||
             (exec->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) != 0))
        {
            exec = _PyCode_TryUpgradeToOpt(interp, code);
        }
        /* Do not specialize against an unpinned FAST execution image that can
         * still be replaced on a subsequent call: call-site feedback and
         * compiled planned calls assume a stable callee _PyCodeExec. */
        if ((exec->jit_lower_flags & (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED)) ==
            _PyEXEC_F_FAST_LOWERED)
        {
            return false;
        }
    }
    return true;
}

/* The same for a specialization that pushes the frame of the function. */
bool
_PySpec_PrepareFunctionForInline(PyCodeObject *code)
{
    return !_PySpec_CodeCreatesGenerator(code) && _PySpec_PrepareFunctionExec(code);
}

/* Returning false indicates a failure. */
bool
_PySpec_FunctionCheckArgs(PyObject *o, int expected_argcount, int family)
{
    assert(Py_IS_TYPE(o, &PyFunction_Type));
    PyFunctionObject *func = (PyFunctionObject *)o;
    PyCodeObject *fcode = (PyCodeObject *)func->func_code;
    FunctionSignature signature = _PySpec_FunctionSignature(fcode);
    if (signature != SIMPLE_SIGNATURE) {
        SPECIALIZATION_FAIL(family, signature == GENERAL_SIGNATURE
                            ? SPEC_FAIL_CODE_COMPLEX_PARAMETERS
                            : SPEC_FAIL_CODE_NOT_OPTIMIZED);
        return false;
    }
    if (fcode->co_argcount != expected_argcount) {
        SPECIALIZATION_FAIL(family, SPEC_FAIL_WRONG_NUMBER_ARGUMENTS);
        return false;
    }
    if (!_PySpec_PrepareFunctionForInline(fcode)) {
        SPECIALIZATION_FAIL(family, SPEC_FAIL_OTHER);
        return false;
    }
    return true;
}

/* Returning 0 indicates a failure. */
uint32_t
_PySpec_FunctionGetVersion(PyObject *o, int family)
{
    assert(Py_IS_TYPE(o, &PyFunction_Type));
    PyFunctionObject *func = (PyFunctionObject *)o;
    uint32_t version = _PyFunction_GetVersionForCurrentState(func);
    if (!_PyFunction_IsVersionValid(version)) {
        SPECIALIZATION_FAIL(family, SPEC_FAIL_OUT_OF_VERSIONS);
        return 0;
    }
    return version;
}

/* The evidence rows of GetItem and SetItem (classify_getitem and
 * classify_setitem, Python/register_ops/items.rop): the arm that a subscript
 * of v by k stands for, as the index of its case in the declared order, with
 * the site's entry holding the operand type versions.  Every arm guards what
 * it relies on, so the entry records evidence and guards nothing. */
enum { GETITEM_LIST_INDEX, GETITEM_TUPLE_INDEX, GETITEM_ASCII, GETITEM_UNICODE_CHAR,
       GETITEM_DICT, GETITEM_LIST_SLICE, GETITEM_GETITEM, GETITEM_NONE };
enum { SETITEM_LIST_INDEX, SETITEM_DICT, SETITEM_NONE };

static bool
item_stage_record(const _PyFbBinary *fb, _PyFbBinary *staged,
                  PyValueBorrow v, PyValueBorrow k)
{
    if (is_shared_entry(&fb->h) || !PyValue_IsObject(v) ||
        !_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET()))
    {
        return false;
    }
    uint32_t prev_shape = (fb->container_shape & _Py_FB_CSHAPE_VALID)
        ? fb->container_shape : 0;
    memset(staged, 0, sizeof(*staged));
    if (prev_shape != 0) {
        staged->container_shape = prev_shape;
    }
    PyTypeObject *vtp = PyValue_TYPE(v);
    PyTypeObject *ktp = PyValue_TYPE(k);
    uint32_t lv = fb_type_version_refresh(vtp);
    if (lv == 0) {
        PyUnstable_Type_AssignVersionTag(vtp);
        lv = fb_type_version_refresh(vtp);
    }
    uint32_t rv = fb_type_version_refresh(ktp);
    if (rv == 0) {
        PyUnstable_Type_AssignVersionTag(ktp);
        rv = fb_type_version_refresh(ktp);
    }
    staged->lhs_version = lv;
    staged->rhs_version = rv;
    return true;
}

static inline void
item_commit_fb(_PyFbBinary *fb, const _PyFbBinary *staged)
{
    memcpy(&fb->h + 1, &staged->h + 1,
           sizeof(_PyFbBinary) - sizeof(_PyFbHeader));
}

/* The old specialize_subscr_getitem: a heap type whose __getitem__ is a
 * simple Python function of two arguments, which the type caches under its
 * version (PyType_Modified() invalidates it).  The lookup neither allocates
 * nor runs code. */
static bool
item_getitem_cached(PyTypeObject *tp)
{
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        _PyInterpreterState_CallsHooked(_PyInterpreterState_GET()))
    {
        return false;
    }
    PyValue descriptor = PyValue_NULL;
    unsigned int tp_version = 0;
    bool cached = false;
    if (_PyType_TryLookupValueNoAlloc(tp, &_Py_ID(__getitem__), &descriptor,
                                      &tp_version) == 1 &&
        PyValue_IsObject(descriptor) &&
        PyFunction_Check(PyValue_AsKnownObjectBorrow(descriptor)))
    {
        PyObject *getitem = PyValue_AsKnownObjectBorrow(descriptor);
        PyCodeObject *code = (PyCodeObject *)PyFunction_GET_CODE(getitem);
        cached = _PySpec_FunctionSignature(code) == SIMPLE_SIGNATURE &&
            code->co_argcount == 2 && _PySpec_PrepareFunctionForInline(code) &&
            _PyType_CacheGetItemForSpecialization(
                (PyHeapTypeObject *)tp, getitem, tp_version);
    }
    PyValue_XCLOSE(descriptor);
    return cached;
}

/* The dunder that the left operand's type runs for a binary operator
 * (NB_ADD ... NB_INPLACE_XOR); an in-place operator runs the plain one when
 * the type has no in-place method, which the admission tests */
PyObject *
_PyRop_BinaryDunderName(uint32_t op)
{
    switch (op) {
        case NB_ADD: case NB_INPLACE_ADD: return &_Py_ID(__add__);
        case NB_SUBTRACT: case NB_INPLACE_SUBTRACT: return &_Py_ID(__sub__);
        case NB_MULTIPLY: case NB_INPLACE_MULTIPLY: return &_Py_ID(__mul__);
        case NB_TRUE_DIVIDE: case NB_INPLACE_TRUE_DIVIDE: return &_Py_ID(__truediv__);
        case NB_FLOOR_DIVIDE: case NB_INPLACE_FLOOR_DIVIDE: return &_Py_ID(__floordiv__);
        case NB_REMAINDER: case NB_INPLACE_REMAINDER: return &_Py_ID(__mod__);
        case NB_AND: case NB_INPLACE_AND: return &_Py_ID(__and__);
        case NB_OR: case NB_INPLACE_OR: return &_Py_ID(__or__);
        case NB_XOR: case NB_INPLACE_XOR: return &_Py_ID(__xor__);
        case NB_LSHIFT: case NB_INPLACE_LSHIFT: return &_Py_ID(__lshift__);
        case NB_RSHIFT: case NB_INPLACE_RSHIFT: return &_Py_ID(__rshift__);
        case NB_MATRIX_MULTIPLY: case NB_INPLACE_MATRIX_MULTIPLY: return &_Py_ID(__matmul__);
        default: return NULL;
    }
}

/* py.Add.PyMethod and py.Binary.PyMethod: the left operand is an instance of
 * a heap type whose dunder for the operator is a simple Python function of
 * two arguments, and the operator's calling scheme runs that function first
 * and alone (_PyNumber_PyMethodAdmits).  The entry keeps the operand types'
 * versions (recorded before: _PyRop_RecordOperands), the function and its
 * version.  The lookup neither allocates nor runs code. */
bool
_PyRop_FindPyMethod(_PyFbBinary *fb, uint32_t op, PyValueBorrow lhs, PyValueBorrow rhs)
{
    PyObject *name = _PyRop_BinaryDunderName(op);
    if (name == NULL || !PyValue_IsObject(lhs) ||
        is_shared_entry((_PyFbHeader *)fb) ||
        !_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET()))
    {
        return false;
    }
    /* The right operand is an object or an inline int or float: its type
     * is what the guard checks, which an inline value shows by its tag */
    uint32_t rhs_kind;
    if (PyValue_IsObject(rhs)) {
        rhs_kind = 0;
    }
    else if (PyValue_IsInlineInt(rhs)) {
        rhs_kind = 1;
    }
    else if (PyValue_IsInlineFloat(rhs)) {
        rhs_kind = 2;
    }
    else {
        return false;
    }
    PyTypeObject *tp = Py_TYPE(PyValue_AsKnownObjectBorrow(lhs));
    PyTypeObject *tr = PyValue_TYPE(rhs);
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) || !_PyNumber_PyMethodAdmits(op, tp, tr)) {
        return false;
    }
    PyValue descriptor = PyValue_NULL;
    unsigned int tp_version = 0;
    bool found = false;
    if (_PyType_TryLookupValueNoAlloc(tp, name, &descriptor, &tp_version) == 1 &&
        PyValue_IsObject(descriptor) &&
        PyFunction_Check(PyValue_AsKnownObjectBorrow(descriptor)))
    {
        PyObject *func = PyValue_AsKnownObjectBorrow(descriptor);
        PyCodeObject *code = (PyCodeObject *)PyFunction_GET_CODE(func);
        uint32_t func_version = _PyFunction_GetVersionForCurrentState((PyFunctionObject *)func);
        if (_PySpec_FunctionSignature(code) == SIMPLE_SIGNATURE && code->co_argcount == 2 &&
            _PySpec_PrepareFunctionForInline(code) &&
            _PyFunction_IsVersionValid(func_version) &&
            tp_version != 0 && tp_version == fb->lhs_version &&
            fb->rhs_version != 0 && fb->rhs_version == fb_type_version(tr))
        {
            fb->rhs_kind = rhs_kind;
            fb->method = (PyFunctionObject *)func;
            fb->func_version = func_version;
            found = true;
        }
    }
    PyValue_XCLOSE(descriptor);
    return found;
}

int
_PyRop_ClassifyGetItem(_PyFbBinary *fb, PyValueBorrow v, PyValueBorrow k)
{
    _PyFbBinary staged;
    if (!item_stage_record(fb, &staged, v, k)) {
        return GETITEM_NONE;
    }
    PyObject *container = PyValue_AsKnownObjectBorrow(v);
    PyTypeObject *tp = Py_TYPE(container);
    bool int_key = PyValue_IsInlineInt(k);
    int chosen = GETITEM_NONE;
    if (tp == &PyList_Type) {
        if (int_key) {
            chosen = GETITEM_LIST_INDEX;
        }
        else if (PyValue_TYPE(k) == &PySlice_Type) {
            chosen = GETITEM_LIST_SLICE;
        }
    }
    else if (tp == &PyTuple_Type) {
        if (int_key) {
            chosen = GETITEM_TUPLE_INDEX;
        }
    }
    else if (tp == &PyUnicode_Type) {
        if (int_key) {
            chosen = PyUnicode_IS_COMPACT_ASCII(container)
                ? GETITEM_ASCII : GETITEM_UNICODE_CHAR;
        }
    }
    else if (tp->tp_as_mapping != NULL &&
             tp->tp_as_mapping->mp_subscript == _PyDict_Subscript)
    {
        uint32_t shape = fb_classify_container_key(k) |
                         fb_classify_dict_table(container);
        if (shape != 0) {
            staged.container_shape |= shape | _Py_FB_CSHAPE_VALID;
        }
        chosen = GETITEM_DICT;
    }
    else if (item_getitem_cached(tp)) {
        chosen = GETITEM_GETITEM;
    }
    /* Every GetItem arm guards its own container/key types directly; the
     * entry records operand type-version evidence (used by Method-JIT 1D/2D
     * buffer planning even when GETITEM_NONE keeps GetItem.Generic). */
    item_commit_fb(fb, &staged);
    return chosen;
}

int
_PyRop_ClassifySetItem(_PyFbBinary *fb, PyValueBorrow v, PyValueBorrow k)
{
    _PyFbBinary staged;
    if (!item_stage_record(fb, &staged, v, k)) {
        return SETITEM_NONE;
    }
    PyObject *container = PyValue_AsKnownObjectBorrow(v);
    PyTypeObject *tp = Py_TYPE(container);
    int chosen = SETITEM_NONE;
    if (tp == &PyList_Type) {
        if (PyValue_IsInlineInt(k)) {
            chosen = SETITEM_LIST_INDEX;
        }
    }
    else if (tp->tp_as_mapping != NULL &&
             tp->tp_as_mapping->mp_ass_subscript == _PyDict_StoreSubscript)
    {
        uint32_t shape = fb_classify_container_key(k) |
                         fb_classify_dict_table(container);
        if (shape != 0) {
            staged.container_shape |= shape | _Py_FB_CSHAPE_VALID;
        }
        chosen = SETITEM_DICT;
    }
    item_commit_fb(fb, &staged);
    return chosen;
}

/** Binary Op Specialization Extensions */

#define SEQ_INT_MULTIPLY_ACTION(NAME, REPEAT, SEQ, COUNT) \
    static PyObject * \
    (NAME)(PyObject *lhs, PyObject *rhs) \
    { \
        Py_ssize_t count = _PyValue_IntAsSsize_t(PyValue_FromObjectBorrow(COUNT)); \
        if (count == -1 && PyErr_Occurred()) { \
            return NULL; \
        } \
        return REPEAT(SEQ, count); \
    }
SEQ_INT_MULTIPLY_ACTION(str_int_multiply,   _PyUnicode_Repeat, lhs, rhs)
SEQ_INT_MULTIPLY_ACTION(int_str_multiply,   _PyUnicode_Repeat, rhs, lhs)
SEQ_INT_MULTIPLY_ACTION(bytes_int_multiply, _PyBytes_Repeat,   lhs, rhs)
SEQ_INT_MULTIPLY_ACTION(int_bytes_multiply, _PyBytes_Repeat,   rhs, lhs)
SEQ_INT_MULTIPLY_ACTION(tuple_int_multiply, _PyTuple_Repeat,   lhs, rhs)
SEQ_INT_MULTIPLY_ACTION(int_tuple_multiply, _PyTuple_Repeat,   rhs, lhs)
#undef SEQ_INT_MULTIPLY_ACTION

static _PyBinaryOpSpecializationDescr binaryop_extend_descrs[] = {
    /* list-list concatenation: _PyList_Concat always allocates a new list */
    {NB_ADD, _PyList_Concat, &PyList_Type, 1, &PyList_Type, &PyList_Type},
    /* tuple-tuple concatenation: _PyTuple_Concat has a zero-length shortcut
       that can return one of the operands, so the result is not guaranteed
       to be a freshly allocated object. */
    {NB_ADD, _PyTuple_Concat, &PyTuple_Type, 0, &PyTuple_Type, &PyTuple_Type},

    /* str * int / int * str: call _PyUnicode_Repeat directly.
       _PyUnicode_Repeat returns the original when n == 1. */
    {NB_MULTIPLY, str_int_multiply, &PyUnicode_Type, 0, &PyUnicode_Type, &PyLong_Type},
    {NB_MULTIPLY, int_str_multiply, &PyUnicode_Type, 0, &PyLong_Type, &PyUnicode_Type},
    {NB_INPLACE_MULTIPLY, str_int_multiply, &PyUnicode_Type, 0, &PyUnicode_Type, &PyLong_Type},
    {NB_INPLACE_MULTIPLY, int_str_multiply, &PyUnicode_Type, 0, &PyLong_Type, &PyUnicode_Type},

    /* bytes + bytes: bytes_concat may return an operand when one side
       is empty, so result is not always unique. */
    {NB_ADD, _PyBytes_Concat, &PyBytes_Type, 0, &PyBytes_Type, &PyBytes_Type},
    {NB_INPLACE_ADD, _PyBytes_Concat, &PyBytes_Type, 0, &PyBytes_Type, &PyBytes_Type},

    /* bytes * int / int * bytes: call _PyBytes_Repeat directly.
       _PyBytes_Repeat returns the original when n == 1. */
    {NB_MULTIPLY, bytes_int_multiply, &PyBytes_Type, 0, &PyBytes_Type, &PyLong_Type},
    {NB_MULTIPLY, int_bytes_multiply, &PyBytes_Type, 0, &PyLong_Type, &PyBytes_Type},
    {NB_INPLACE_MULTIPLY, bytes_int_multiply, &PyBytes_Type, 0, &PyBytes_Type, &PyLong_Type},
    {NB_INPLACE_MULTIPLY, int_bytes_multiply, &PyBytes_Type, 0, &PyLong_Type, &PyBytes_Type},

    /* tuple * int / int * tuple: call _PyTuple_Repeat directly.
       _PyTuple_Repeat returns the original when n == 1. */
    {NB_MULTIPLY, tuple_int_multiply, &PyTuple_Type, 0, &PyTuple_Type, &PyLong_Type},
    {NB_MULTIPLY, int_tuple_multiply, &PyTuple_Type, 0, &PyLong_Type, &PyTuple_Type},
    {NB_INPLACE_MULTIPLY, tuple_int_multiply, &PyTuple_Type, 0, &PyTuple_Type, &PyLong_Type},
    {NB_INPLACE_MULTIPLY, int_tuple_multiply, &PyTuple_Type, 0, &PyLong_Type, &PyTuple_Type},

    /* dict | dict */
    {NB_OR, _PyDict_Or, &PyDict_Type, 1, &PyDict_Type, &PyDict_Type},
    {NB_INPLACE_OR, _PyDict_IOr, &PyDict_Type, 0, &PyDict_Type, &PyDict_Type},
};

static int
binary_op_extended_specialization(PyObject *lhs, PyObject *rhs, int oparg,
                                  _PyBinaryOpSpecializationDescr **descr)
{
    size_t n = sizeof(binaryop_extend_descrs)/sizeof(_PyBinaryOpSpecializationDescr);
    for (size_t i = 0; i < n; i++) {
        _PyBinaryOpSpecializationDescr *d = &binaryop_extend_descrs[i];
        if (d->oparg != oparg) {
            continue;
        }
        int match = Py_TYPE(lhs) == d->lhs_type && Py_TYPE(rhs) == d->rhs_type;
        if (match) {
            *descr = d;
            return 1;
        }
    }
    return 0;
}

#ifdef Py_STATS
int
 _PySpecialization_ClassifyIterator(PyObject *iter)
{
    if (PyGen_CheckExact(iter)) {
        return SPEC_FAIL_ITER_GENERATOR;
    }
    if (PyCoro_CheckExact(iter)) {
        return SPEC_FAIL_ITER_COROUTINE;
    }
    if (PyAsyncGen_CheckExact(iter)) {
        return SPEC_FAIL_ITER_ASYNC_GENERATOR;
    }
    if (PyAsyncGenASend_CheckExact(iter)) {
        return SPEC_FAIL_ITER_ASYNC_GENERATOR_SEND;
    }
    PyTypeObject *t = Py_TYPE(iter);
    if (t == &PyListIter_Type) {
        return SPEC_FAIL_ITER_LIST;
    }
    if (t == &PyTupleIter_Type) {
        return SPEC_FAIL_ITER_TUPLE;
    }
    if (t == &PyDictIterKey_Type) {
        return SPEC_FAIL_ITER_DICT_KEYS;
    }
    if (t == &PyDictIterValue_Type) {
        return SPEC_FAIL_ITER_DICT_VALUES;
    }
    if (t == &PyDictIterItem_Type) {
        return SPEC_FAIL_ITER_DICT_ITEMS;
    }
    if (t == &PySetIter_Type) {
        return SPEC_FAIL_ITER_SET;
    }
    if (t == &PyUnicodeIter_Type) {
        return SPEC_FAIL_ITER_STRING;
    }
    if (t == &PyBytesIter_Type) {
        return SPEC_FAIL_ITER_BYTES;
    }
    if (t == &PyRangeIter_Type) {
        return SPEC_FAIL_ITER_RANGE;
    }
    if (t == &PyEnum_Type) {
        return SPEC_FAIL_ITER_ENUMERATE;
    }
    if (t == &PyMap_Type) {
        return SPEC_FAIL_ITER_MAP;
    }
    if (t == &PyZip_Type) {
        return SPEC_FAIL_ITER_ZIP;
    }
    if (t == &PySeqIter_Type) {
        return SPEC_FAIL_ITER_SEQ_ITER;
    }
    if (t == &PyListRevIter_Type) {
        return SPEC_FAIL_ITER_REVERSED_LIST;
    }
    if (t == &_PyUnicodeASCIIIter_Type) {
        return SPEC_FAIL_ITER_ASCII_STRING;
    }
    const char *name = t->tp_name;
    if (strncmp(name, "itertools", 9) == 0) {
        return SPEC_FAIL_ITER_ITERTOOLS;
    }
    if (strncmp(name, "callable_iterator", 17) == 0) {
        return SPEC_FAIL_ITER_CALLABLE;
    }
    return SPEC_FAIL_OTHER;
}
#endif   // Py_STATS

static int
check_type_always_true(PyTypeObject *ty)
{
    PyNumberMethods *nb = ty->tp_as_number;
    if (nb && nb->nb_bool) {
        return SPEC_FAIL_TO_BOOL_NUMBER;
    }
    PyMappingMethods *mp = ty->tp_as_mapping;
    if (mp && mp->mp_length) {
        return SPEC_FAIL_TO_BOOL_MAPPING;
    }
    PySequenceMethods *sq = ty->tp_as_sequence;
    if (sq && sq->sq_length) {
      return SPEC_FAIL_TO_BOOL_SEQUENCE;
    }
    return 0;
}

static int
type_valid(PyTypeObject *Py_UNUSED(ty))
{
    return 0;
}

/* The truth rows' adaptation (Python/register_ops/truth.rop): the entry
 * takes the operand's type version, and a type whose version the arm may
 * guard is validated, which can assign the version. */
void
_PyRop_BeginTruth(_PyFbUnary *fb, PyValueBorrow v)
{
    fb->type_version = fb_type_version_refresh(PyValue_TYPE(v));
}

/* Whether the type of v defines __iter__ as a generator function of the one
 * argument: the type then caches the function under its version, which
 * PyType_Modified() invalidates, and IterOpen.GenMethod makes the generator
 * at once, with no call of the function. */
bool
_PyRop_ValidateGenMethod(PyValueBorrow v)
{
    PyTypeObject *tp = PyValue_TYPE(v);
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        tp->tp_iter != _PyType_SlotIter ||
        _PyInterpreterState_CallsHooked(_PyInterpreterState_GET()))
    {
        return false;
    }
    PyValue descriptor = PyValue_NULL;
    unsigned int tp_version = 0;
    bool cached = false;
    if (_PyType_TryLookupValueNoAlloc(tp, &_Py_ID(__iter__), &descriptor,
                                      &tp_version) == 1 &&
        PyValue_IsObject(descriptor) &&
        PyFunction_Check(PyValue_AsKnownObjectBorrow(descriptor)))
    {
        PyObject *iter = PyValue_AsKnownObjectBorrow(descriptor);
        PyFunctionObject *func = (PyFunctionObject *)iter;
        PyCodeObject *code = (PyCodeObject *)func->func_code;
        // An async generator or coroutine is no iterator, and GET_ITER
        // reports it
        cached = func->vectorcall == _PyFunction_Vectorcall &&
            (code->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR))
                == CO_GENERATOR &&
            _PySpec_FunctionSignature(code) == SIMPLE_SIGNATURE &&
            code->co_argcount == 1 && _PySpec_PrepareFunctionExec(code) &&
            _PyType_CacheIterForSpecialization((PyHeapTypeObject *)tp, iter,
                                               tp_version);
    }
    PyValue_XCLOSE(descriptor);
    return cached;
}

bool
_PyRop_ValidatePlain(_PyFbUnary *fb, PyValueBorrow v)
{
    PyTypeObject *tp = PyValue_TYPE(v);
    unsigned int version = 0;
    if (!PyType_HasFeature(tp, Py_TPFLAGS_HEAPTYPE)
        || _PyType_Validate(tp, check_type_always_true, &version) != 0) {
        return false;
    }
    assert(version);
    fb->type_version = version;
    return true;
}

bool
_PyRop_ValidateSlot(_PyFbUnary *fb, PyValueBorrow v)
{
    unsigned int version = 0;
    if (_PyType_Validate(PyValue_TYPE(v), type_valid, &version) != 0) {
        return false;
    }
    assert(version);
    fb->type_version = version;
    return true;
}




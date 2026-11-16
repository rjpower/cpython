#ifndef Py_INTERNAL_IR_EXCEPTION_H
#define Py_INTERNAL_IR_EXCEPTION_H
#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

/* Semantic recovery is independent of optional line/column information.
 * The shared empty bytes object is the canonical no-EH/no-recovery case. */
#define _PyIR_SEMANTIC_HEADER 24
#define _PyIR_RECOVERY_FIELDS 7
#define _PyIR_RECOVERY_RECORD (_PyIR_RECOVERY_FIELDS * 4)
#define _PyIR_KEEP_RECORD 8
#define _PyIR_EDGE_FALLTHROUGH 0
#define _PyIR_EDGE_TAKEN 1

typedef struct {
    const unsigned char *exceptions;
    uint32_t exceptions_size;
    const unsigned char *records;
    uint32_t nrecords;
    const unsigned char *sets;
    uint32_t nsets;
    const unsigned char *homes;
    uint32_t nhomes;
} _PyIRSemanticMap;

typedef struct {
    int32_t from, to, edge, handler, exc_slot, lasti, keep_set;
} _PyIRRecoveryEvent;
static_assert(sizeof(_PyIRRecoveryEvent) == _PyIR_RECOVERY_RECORD,
              "recovery serialization must not contain padding");

static inline uint32_t
_PyIRSemantic_Read32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
_PyIRSemantic_Write32(unsigned char *p, uint32_t value)
{
    for (int i = 0; i < 4; i++) {
        p[i] = (unsigned char)(value >> (8 * i));
    }
}

/* There is no unversioned nonempty semantic representation. */
static inline int
_PyIRSemantic_Decode(const char *bytes, Py_ssize_t size, _PyIRSemanticMap *map)
{
    const unsigned char *p = (const unsigned char *)bytes;
    if (size == 0) {
        *map = (_PyIRSemanticMap){.exceptions = p};
        return 1;
    }
    if (size < _PyIR_SEMANTIC_HEADER || (uint64_t)size > UINT32_MAX ||
        memcmp(p, "IRSC", 4) != 0 || _PyIRSemantic_Read32(p + 4) != 2)
    {
        return -1;
    }
    uint32_t nexceptions = _PyIRSemantic_Read32(p + 8);
    uint32_t nrecords = _PyIRSemantic_Read32(p + 12);
    uint32_t nsets = _PyIRSemantic_Read32(p + 16);
    uint32_t nhomes = _PyIRSemantic_Read32(p + 20);
    uint64_t expected = _PyIR_SEMANTIC_HEADER + (uint64_t)nexceptions +
                        (uint64_t)nrecords * _PyIR_RECOVERY_RECORD +
                        (uint64_t)nsets * _PyIR_KEEP_RECORD +
                        (uint64_t)nhomes * 2;
    if (expected != (uint64_t)size || (!nexceptions && !nrecords) || !nsets) {
        return -1;
    }
    const unsigned char *records = p + _PyIR_SEMANTIC_HEADER + nexceptions;
    const unsigned char *sets = records + (size_t)nrecords * _PyIR_RECOVERY_RECORD;
    *map = (_PyIRSemanticMap){p + _PyIR_SEMANTIC_HEADER, nexceptions,
                             records, nrecords, sets, nsets,
                             sets + (size_t)nsets * _PyIR_KEEP_RECORD, nhomes};
    return 1;
}

static inline uint16_t
_PyIRSemantic_KeepHome(const _PyIRSemanticMap *map, uint32_t index)
{
    assert(index < map->nhomes);
    const unsigned char *p = map->homes + (size_t)index * 2;
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static inline void
_PyIRSemantic_KeepSet(const _PyIRSemanticMap *map, uint32_t index,
                      uint32_t *first, uint32_t *count)
{
    assert(index < map->nsets);
    const unsigned char *p = map->sets + (size_t)index * _PyIR_KEEP_RECORD;
    *first = _PyIRSemantic_Read32(p);
    *count = _PyIRSemantic_Read32(p + 4);
}

/* A keep set selects existing readable homes; it establishes no value fact. */
static inline int
_PyIRSemantic_Keeps(const _PyIRSemanticMap *map, uint32_t set, int home)
{
    if (set == 0) {
        return 0;
    }
    uint32_t first, count;
    _PyIRSemantic_KeepSet(map, set, &first, &count);
    uint32_t end = first + count;
    while (first < end) {
        uint32_t mid = first + (end - first) / 2;
        int value = _PyIRSemantic_KeepHome(map, mid);
        if (value == home) {
            return 1;
        }
        if (value < home) {
            first = mid + 1;
        }
        else {
            end = mid;
        }
    }
    return 0;
}

static inline int
_PyIRSemantic_KeepSetsValid(const _PyIRSemanticMap *map, int nlocals, int nslots)
{
    if (!map->nsets) {
        return !map->exceptions_size && !map->nrecords && !map->nhomes;
    }
    uint32_t next = 0;
    for (uint32_t set = 0; set < map->nsets; set++) {
        uint32_t first, count;
        _PyIRSemantic_KeepSet(map, set, &first, &count);
        if (first != next || count > map->nhomes - next ||
            (set == 0 ? count != 0 : count == 0))
        {
            return 0;
        }
        int previous = nlocals - 1;
        for (uint32_t i = 0; i < count; i++) {
            int home = _PyIRSemantic_KeepHome(map, first + i);
            if (home <= previous || home >= nslots) {
                return 0;
            }
            previous = home;
        }
        next += count;
    }
    return next == map->nhomes;
}

static inline _PyIRSemanticMap
_PyIRSemantic_Stored(PyObject *exceptiontable)
{
    _PyIRSemanticMap map;
    if (_PyIRSemantic_Decode(PyBytes_AS_STRING(exceptiontable),
                            PyBytes_GET_SIZE(exceptiontable), &map) != 1)
    {
        Py_FatalError("invalid normalized IR semantic map");
    }
    return map;
}

static inline void
_PyIRSemantic_Event(const _PyIRSemanticMap *map, uint32_t index,
                    _PyIRRecoveryEvent *event)
{
    assert(index < map->nrecords);
    const unsigned char *p = map->records + (size_t)index * _PyIR_RECOVERY_RECORD;
    int32_t values[_PyIR_RECOVERY_FIELDS];
    for (int i = 0; i < _PyIR_RECOVERY_FIELDS; i++) {
        values[i] = (int32_t)_PyIRSemantic_Read32(p + i * 4);
    }
    memcpy(event, values, sizeof(*event));
}

static inline void
_PyIRSemantic_EncodeEvent(unsigned char *p, const _PyIRRecoveryEvent *event)
{
    int32_t values[_PyIR_RECOVERY_FIELDS];
    memcpy(values, event, sizeof(*event));
    for (int i = 0; i < _PyIR_RECOVERY_FIELDS; i++) {
        _PyIRSemantic_Write32(p + i * 4, (uint32_t)values[i]);
    }
}

static inline PyObject *
_PyIRSemantic_Pack(const unsigned char *exceptions, uint32_t exceptions_size,
                   const unsigned char *records, uint32_t nrecords,
                   const unsigned char *sets, uint32_t nsets,
                   const unsigned char *homes, uint32_t nhomes)
{
    if (!exceptions_size && !nrecords) {
        return Py_GetConstant(Py_CONSTANT_EMPTY_BYTES);
    }
    uint64_t size = _PyIR_SEMANTIC_HEADER + (uint64_t)exceptions_size +
                    (uint64_t)nrecords * _PyIR_RECOVERY_RECORD +
                    (uint64_t)nsets * _PyIR_KEEP_RECORD + (uint64_t)nhomes * 2;
    if (size > PY_SSIZE_T_MAX || size > UINT32_MAX) {
        return PyErr_NoMemory();
    }
    PyObject *result = PyBytes_FromStringAndSize(NULL, (Py_ssize_t)size);
    if (result == NULL) {
        return NULL;
    }
    unsigned char *p = (unsigned char *)PyBytes_AS_STRING(result);
    memcpy(p, "IRSC", 4);
    _PyIRSemantic_Write32(p + 4, 2);
    _PyIRSemantic_Write32(p + 8, exceptions_size);
    _PyIRSemantic_Write32(p + 12, nrecords);
    _PyIRSemantic_Write32(p + 16, nsets);
    _PyIRSemantic_Write32(p + 20, nhomes);
    if (exceptions_size) {
        memcpy(p + _PyIR_SEMANTIC_HEADER, exceptions, exceptions_size);
    }
    if (nrecords) {
        memcpy(p + _PyIR_SEMANTIC_HEADER + exceptions_size, records,
               (size_t)nrecords * _PyIR_RECOVERY_RECORD);
    }
    size_t offset = _PyIR_SEMANTIC_HEADER + (size_t)exceptions_size +
                    (size_t)nrecords * _PyIR_RECOVERY_RECORD;
    if (nsets) {
        memcpy(p + offset, sets, (size_t)nsets * _PyIR_KEEP_RECORD);
    }
    if (nhomes) {
        memcpy(p + offset + (size_t)nsets * _PyIR_KEEP_RECORD,
               homes, (size_t)nhomes * 2);
    }
    return result;
}

/* Cold readers share the marked, sorted exception-table contract used by
 * runtime lookup. Geometry is passed explicitly for code construction. */
typedef struct {
    int start, end, target, slot, lasti, keep_set;
} _PyIRExceptionEntry;

static inline int
_PyIR_ExceptionVarint(const unsigned char **cursor, const unsigned char *end,
                      int *value)
{
    uint32_t result = 0;
    unsigned char byte;
    do {
        if (*cursor == end || result > ((uint32_t)INT_MAX >> 6)) {
            return -1;
        }
        byte = *(*cursor)++;
        result = (result << 6) | (byte & 63);
    } while (byte & 64);
    *value = (int)result;
    return 0;
}

static inline int
_PyIR_ExceptionNext(const unsigned char **cursor, const unsigned char *end,
                    _PyIRExceptionEntry *entry)
{
    int fields[5];
    for (int f = 0; f < 5; f++) {
        const unsigned char *first = *cursor;
        if (*cursor == end || ((**cursor & 128) != (f == 0 ? 128 : 0)) ||
            _PyIR_ExceptionVarint(cursor, end, &fields[f]) < 0)
        {
            return -1;
        }
        for (const unsigned char *p = first + 1; p < *cursor; p++) {
            if (*p & 128) {
                return -1;
            }
        }
    }
    if (fields[1] > INT_MAX - fields[0]) {
        return -1;
    }
    *entry = (_PyIRExceptionEntry){fields[0], fields[0] + fields[1],
                                   fields[2], fields[3] >> 1, fields[3] & 1,
                                   fields[4]};
    return 0;
}

static inline int
_PyIR_ExceptionTableValid(const unsigned char *cursor, const unsigned char *end,
                          int nwords, int nlocals, int nslots)
{
    int previous_end = 0;
    while (cursor < end) {
        _PyIRExceptionEntry entry;
        if (_PyIR_ExceptionNext(&cursor, end, &entry) < 0 ||
            entry.start < previous_end || entry.end <= entry.start ||
            entry.end > nwords || entry.target >= nwords ||
            entry.slot - entry.lasti < nlocals || entry.slot >= nslots)
        {
            return 0;
        }
        previous_end = entry.end;
    }
    return 1;
}
#endif

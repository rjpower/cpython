#ifndef Py_INTERNAL_IR_EXCEPTION_H
#define Py_INTERNAL_IR_EXCEPTION_H
#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_ir.h"  // transfer and retained-range descriptors

/* Semantic recovery is independent of optional line/column information.
 * The shared empty bytes object is the canonical no-EH/no-recovery case. */
#define _PyIR_SEMANTIC_HEADER 24
#define _PyIR_RECOVERY_FIELDS 4
#define _PyIR_RECOVERY_RECORD (_PyIR_RECOVERY_FIELDS * 4)
#define _PyIR_TRANSFER_RECORD 16
#define _PyIR_RETAINED_RECORD 6
#define _PyIR_EDGE_FALLTHROUGH 0
#define _PyIR_EDGE_TAKEN 1

typedef struct {
    const unsigned char *exceptions;
    uint32_t exceptions_size;
    const unsigned char *records;
    uint32_t nrecords;
    const unsigned char *transfers;
    uint32_t ntransfers;
    const unsigned char *ranges;
    uint32_t nranges;
} _PyIRSemanticMap;

typedef struct {
    int32_t from, to, edge, transfer;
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
    uint32_t ntransfers = _PyIRSemantic_Read32(p + 16);
    uint32_t nranges = _PyIRSemantic_Read32(p + 20);
    uint64_t expected = _PyIR_SEMANTIC_HEADER + (uint64_t)nexceptions +
                        (uint64_t)nrecords * _PyIR_RECOVERY_RECORD +
                        (uint64_t)ntransfers * _PyIR_TRANSFER_RECORD +
                        (uint64_t)nranges * _PyIR_RETAINED_RECORD;
    if (expected != (uint64_t)size || ntransfers > INT32_MAX ||
        (!nexceptions && !nrecords && !ntransfers && !nranges)) {
        return -1;
    }
    const unsigned char *records = p + _PyIR_SEMANTIC_HEADER + nexceptions;
    const unsigned char *transfers = records + (size_t)nrecords * _PyIR_RECOVERY_RECORD;
    *map = (_PyIRSemanticMap){
        .exceptions = p + _PyIR_SEMANTIC_HEADER, .exceptions_size = nexceptions,
        .records = records, .nrecords = nrecords,
        .transfers = transfers, .ntransfers = ntransfers,
        .ranges = transfers + (size_t)ntransfers * _PyIR_TRANSFER_RECORD,
        .nranges = nranges};
    return 1;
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

/* Serialized tables can follow a byte-sized varint stream. Decode through
 * aligned local values; never return a typed pointer into those bytes. */
static inline void
_PyIRSemantic_Transfer(const _PyIRSemanticMap *map, uint32_t index,
                      _PyIRExceptionTransfer *transfer)
{
    assert(index < map->ntransfers);
    const unsigned char *p = map->transfers + (size_t)index * _PyIR_TRANSFER_RECORD;
    *transfer = (_PyIRExceptionTransfer){
        _PyIRSemantic_Read32(p), _PyIRSemantic_Read32(p + 4),
        _PyIRSemantic_Read32(p + 8),
        (uint16_t)(p[12] | (uint16_t)p[13] << 8),
        (uint16_t)(p[14] | (uint16_t)p[15] << 8)};
}

static inline void
_PyIRSemantic_EncodeTransfer(unsigned char *p, const _PyIRExceptionTransfer *transfer)
{
    _PyIRSemantic_Write32(p, transfer->target);
    _PyIRSemantic_Write32(p + 4, transfer->first_range);
    _PyIRSemantic_Write32(p + 8, transfer->nranges);
    p[12] = (unsigned char)transfer->exception;
    p[13] = (unsigned char)(transfer->exception >> 8);
    p[14] = (unsigned char)transfer->lasti;
    p[15] = (unsigned char)(transfer->lasti >> 8);
}

static inline void
_PyIRSemantic_Range(const _PyIRSemanticMap *map, uint32_t index,
                   _PyIRPhaseRange *range)
{
    assert(index < map->nranges);
    unsigned char bytes[_PyIR_RETAINED_RECORD];
    memcpy(bytes, map->ranges + (size_t)index * sizeof(bytes), sizeof(bytes));
    *range = (_PyIRPhaseRange){
        (uint16_t)(bytes[0] | (uint16_t)bytes[1] << 8),
        (uint16_t)(bytes[2] | (uint16_t)bytes[3] << 8), bytes[4], bytes[5]};
}

static inline void
_PyIRSemantic_EncodeRange(unsigned char *p, const _PyIRPhaseRange *range)
{
    p[0] = (unsigned char)range->begin;
    p[1] = (unsigned char)(range->begin >> 8);
    p[2] = (unsigned char)range->end;
    p[3] = (unsigned char)(range->end >> 8);
    p[4] = range->flags;
    p[5] = range->reserved;
}

static inline int
_PyIRSemantic_TransfersValid(const _PyIRSemanticMap *map, int nwords,
                            int nlocals, int nslots)
{
    if (nwords < 0 || nlocals < 0 || nslots < nlocals ||
        nslots > IR_MAX_SLOTS || map->ntransfers > INT32_MAX)
    {
        return 0;
    }
    for (uint32_t r = 0; r < map->nranges; r++) {
        _PyIRPhaseRange range;
        _PyIRSemantic_Range(map, r, &range);
        if (range.begin >= range.end || range.end > nslots - nlocals ||
            range.flags != 0 || range.reserved != 0)
        {
            return 0;
        }
    }
    for (uint32_t t = 0; t < map->ntransfers; t++) {
        _PyIRExceptionTransfer transfer;
        _PyIRSemantic_Transfer(map, t, &transfer);
        if (transfer.target >= (uint32_t)nwords ||
            transfer.first_range > map->nranges ||
            transfer.nranges > map->nranges - transfer.first_range ||
            transfer.exception < nlocals || transfer.exception >= nslots ||
            (transfer.lasti != IR_NO_DST &&
             (transfer.lasti < nlocals || transfer.lasti >= nslots ||
              transfer.lasti == transfer.exception)))
        {
            return 0;
        }
        int previous = 0;
        for (uint32_t r = 0; r < transfer.nranges; r++) {
            _PyIRPhaseRange range;
            _PyIRSemantic_Range(map, transfer.first_range + r, &range);
            if ((r && range.begin <= previous) ||
                (transfer.exception - nlocals >= range.begin &&
                 transfer.exception - nlocals < range.end) ||
                (transfer.lasti != IR_NO_DST &&
                 transfer.lasti - nlocals >= range.begin &&
                 transfer.lasti - nlocals < range.end))
            {
                return 0;
            }
            previous = range.end;
        }
    }
    return 1;
}

static inline int
_PyIRSemantic_Retains(const _PyIRSemanticMap *map,
                      const _PyIRExceptionTransfer *transfer, int scratch_home)
{
    if (scratch_home < 0) {
        return 0;
    }
    uint32_t low = 0, high = transfer->nranges;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        _PyIRPhaseRange range;
        _PyIRSemantic_Range(map, transfer->first_range + mid, &range);
        if (range.end <= scratch_home) {
            low = mid + 1;
        }
        else {
            high = mid;
        }
    }
    if (low == transfer->nranges) {
        return 0;
    }
    _PyIRPhaseRange range;
    _PyIRSemantic_Range(map, transfer->first_range + low, &range);
    return range.begin <= scratch_home;
}

static inline PyObject *
_PyIRSemantic_Pack(const unsigned char *exceptions, uint32_t exceptions_size,
                   const unsigned char *records, uint32_t nrecords,
                   const unsigned char *transfers, uint32_t ntransfers,
                   const unsigned char *ranges, uint32_t nranges)
{
    if (!exceptions_size && !nrecords && !ntransfers && !nranges) {
        return Py_GetConstant(Py_CONSTANT_EMPTY_BYTES);
    }
    uint64_t size = _PyIR_SEMANTIC_HEADER + (uint64_t)exceptions_size +
                    (uint64_t)nrecords * _PyIR_RECOVERY_RECORD +
                    (uint64_t)ntransfers * _PyIR_TRANSFER_RECORD +
                    (uint64_t)nranges * _PyIR_RETAINED_RECORD;
    if (size > PY_SSIZE_T_MAX || size > UINT32_MAX || ntransfers > INT32_MAX) {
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
    _PyIRSemantic_Write32(p + 16, ntransfers);
    _PyIRSemantic_Write32(p + 20, nranges);
    if (exceptions_size) {
        memcpy(p + _PyIR_SEMANTIC_HEADER, exceptions, exceptions_size);
    }
    if (nrecords) {
        memcpy(p + _PyIR_SEMANTIC_HEADER + exceptions_size, records,
               (size_t)nrecords * _PyIR_RECOVERY_RECORD);
    }
    p += _PyIR_SEMANTIC_HEADER + exceptions_size +
         (size_t)nrecords * _PyIR_RECOVERY_RECORD;
    if (ntransfers) {
        memcpy(p, transfers, (size_t)ntransfers * _PyIR_TRANSFER_RECORD);
    }
    if (nranges) {
        memcpy(p + (size_t)ntransfers * _PyIR_TRANSFER_RECORD, ranges,
               (size_t)nranges * _PyIR_RETAINED_RECORD);
    }
    return result;
}

/* Cold readers share the marked, sorted exception-table contract used by
 * runtime lookup. Geometry is passed explicitly for code construction. */
typedef struct {
    int start, end;
    int32_t transfer;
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
    int fields[3];
    for (int f = 0; f < 3; f++) {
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
                                   fields[2]};
    return 0;
}

static inline int
_PyIR_ExceptionTableValid(const unsigned char *cursor, const unsigned char *end,
                          int nwords, uint32_t ntransfers)
{
    int previous_end = 0;
    while (cursor < end) {
        _PyIRExceptionEntry entry;
        if (_PyIR_ExceptionNext(&cursor, end, &entry) < 0 ||
            entry.start < previous_end || entry.end <= entry.start ||
            entry.end > nwords || (uint32_t)entry.transfer >= ntransfers)
        {
            return 0;
        }
        previous_end = entry.end;
    }
    return 1;
}
#endif

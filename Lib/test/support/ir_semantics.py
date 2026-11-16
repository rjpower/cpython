"""Builders for deliberate serialized IR recovery/position test images."""

import struct


def semantic_table(exceptions=b"", records=(), keep_sets=((),)):
    records = tuple(records)
    keep_sets = tuple(tuple(homes) for homes in keep_sets)
    if not exceptions and not records:
        return b""
    pool, sets = [], []
    for homes in keep_sets:
        sets.append((len(pool), len(homes)))
        pool.extend(homes)
    return (b"IRSC" + struct.pack("<5I", 2, len(exceptions), len(records),
                                  len(sets), len(pool)) + exceptions +
            b"".join(struct.pack("<7i", *row) for row in records) +
            b"".join(struct.pack("<2I", *row) for row in sets) +
            struct.pack(f"<{len(pool)}H", *pool))


def semantic_parts(data):
    if not data:
        return b"", [], ((),)
    magic, version, size, count, nsets, nhomes = struct.unpack_from("<4s5I", data)
    assert (magic, version) == (b"IRSC", 2)
    end = 24 + size + 28 * count
    assert len(data) == end + 8 * nsets + 2 * nhomes
    descriptors = struct.iter_unpack("<2I", data[end:end + 8 * nsets])
    pool = struct.unpack_from(f"<{nhomes}H", data, end + 8 * nsets)
    keep_sets = tuple(tuple(pool[first:first + length]) for first, length in descriptors)
    return (data[24:24 + size],
            list(struct.iter_unpack("<7i", data[24 + size:end])), keep_sets)


def position_table(locations=b"", records=()):
    records = tuple(records)
    return (b"IRSM" + struct.pack("<III", 2, len(locations), len(records)) +
            locations + b"".join(struct.pack("<4i", *row) for row in records))


def position_parts(data):
    magic, version, size, count = struct.unpack_from("<4sIII", data)
    assert (magic, version) == (b"IRSM", 2)
    assert len(data) == 16 + size + 16 * count
    return data[16:16 + size], list(struct.iter_unpack("<4i", data[16 + size:]))


def observation_records(code):
    import _opcode
    _, positions = position_parts(code.co_linetable)
    recovery = _opcode.get_recovery_entries(code)
    assert not positions or len(positions) == len(recovery)
    return [(*row[:3], *(positions[i] if positions else (-1,) * 4), *row[3:])
            for i, row in enumerate(recovery)]


def observation_tables(locations, records, exceptions=b"", keep_sets=((),)):
    """Split deliberate eleven-field observer fixtures into the two containers."""
    records = tuple(records)
    return {
        "co_exceptiontable": semantic_table(
            exceptions, [(*row[:3], *row[7:]) for row in records], keep_sets),
        "co_linetable": position_table(locations, [row[3:7] for row in records]),
    }

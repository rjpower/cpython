"""Builders for deliberate serialized IR recovery/position test images."""

import struct


def semantic_table(exceptions=b"", records=(), transfers=(), ranges=()):
    records = tuple(records)
    transfers = tuple(transfers)
    ranges = tuple(ranges)
    if not exceptions and not records and not transfers and not ranges:
        return b""
    return (b"IRSC" + struct.pack("<5I", 2, len(exceptions), len(records),
                                 len(transfers), len(ranges)) + exceptions +
            b"".join(struct.pack("<4i", *row) for row in records) +
            b"".join(struct.pack("<3I2H", *row) for row in transfers) +
            b"".join(struct.pack("<2H2B", *row) for row in ranges))


def semantic_parts(data):
    if not data:
        return b"", [], [], []
    magic, version, size, count, ntransfers, nranges = struct.unpack_from("<4s5I", data)
    assert (magic, version) == (b"IRSC", 2)
    assert len(data) == 24 + size + 16 * (count + ntransfers) + 6 * nranges
    end_exceptions = 24 + size
    end_records = end_exceptions + 16 * count
    end_transfers = end_records + 16 * ntransfers
    return (data[24:end_exceptions],
            list(struct.iter_unpack("<4i", data[end_exceptions:end_records])),
            list(struct.iter_unpack("<3I2H", data[end_records:end_transfers])),
            list(struct.iter_unpack("<2H2B", data[end_transfers:])))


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


def observation_tables(locations, records, exceptions=b"", *, transfers=(), ranges=()):
    """Split deliberate eight-field observer fixtures into the two containers."""
    records = tuple(records)
    return {
        "co_exceptiontable": semantic_table(
            exceptions, [(*row[:3], row[7]) for row in records], transfers, ranges),
        "co_linetable": position_table(locations, [row[3:7] for row in records]),
    }
